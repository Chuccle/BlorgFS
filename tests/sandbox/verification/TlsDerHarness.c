//
// CBMC proof harnesses for the certificate parsing in the real Tls.c: the
// DER reader, and the two functions that walk a server's certificate and
// its CertificateVerify message with it.
//
// This includes the driver's own translation unit rather than a copy, so
// what CBMC proves is a property of the shipping code. All of it advances a
// cursor through attacker-supplied bytes in kernel mode, where a read past
// the end is a kernel out-of-bounds read.
//
// CBMC explores every byte value and every length up to each harness's
// bound exhaustively -- not a sample of them -- and its own --bounds-check
// and --pointer-check prove the absence of out-of-bounds access over that
// whole space. The explicit assertions add the contract properties the
// callers rely on and which no memory-safety check would catch on its own.
//
// Tls.c is found through the include path so that Invoke-BlorgProofs.ps1
// can put a deliberately broken copy in front of it.
//

#include "Tls.c"

//
// Vacuity guard. Invoke-BlorgProofs.ps1 runs every harness a second time
// with this defined and requires each REACHED to FAIL: an assert(0) that
// passes marks code nothing reaches, and every property "proved" there was
// proved of nothing. A truncated loop or an over-strong assumption
// produces exactly that, silently. Every branch that asserts has one.
//
#ifdef BLORGFS_PROOF_REACHABILITY_PROBE
#define REACHED(What) __CPROVER_assert(0, "reached: " What)
#else
#define REACHED(What)
#endif

#define DER_HARNESS_BYTES 8

//
// Room for the eight nested headers a certificate opens with, some of them
// empty and some not, and past a P-256 signature at its longest (76 bytes).
//
#define CERTIFICATE_HARNESS_BYTES 40
#define VERIFY_HARNESS_BYTES 80

void TlsDerReadTlvHarness(void)
{
    UCHAR buffer[DER_HARNESS_BYTES];

    ULONG length;
    __CPROVER_assume(length <= DER_HARNESS_BYTES);

    UCHAR expectedTag;

    const UCHAR* cursor = buffer;
    const UCHAR* end = buffer + length;

    ULONG valueLength = 0;

    BOOLEAN parsed = TlsDerReadTlv(&cursor, end, expectedTag, &valueLength);

    //
    // The cursor must remain a valid position inside the buffer whatever
    // the input said, because every caller keeps parsing from it.
    //
    __CPROVER_assert(cursor >= buffer, "cursor never moves before the buffer");
    __CPROVER_assert(cursor <= end, "cursor never moves past the end");

    //
    // On success the reported value length must fit in what is left, or
    // the caller's subsequent read of the value walks off the end. On
    // failure the cursor must not have moved.
    //
    if (parsed)
    {
        __CPROVER_assert(valueLength <= (ULONG)(end - cursor),
            "reported value length fits within the remaining buffer");
        REACHED("a header was read");
    }
    else
    {
        __CPROVER_assert(cursor == buffer, "a failed read leaves the cursor");
        REACHED("a header was refused");
    }
}

//
// What the caller hashes and compares with the pin is this span, so it must
// lie inside the certificate and be one whole SEQUENCE.
//
void TlsExtractSpkiHarness(void)
{
    UCHAR certificate[CERTIFICATE_HARNESS_BYTES];

    ULONG length;
    __CPROVER_assume(length <= CERTIFICATE_HARNESS_BYTES);

    const UCHAR* spki = NULL;
    ULONG spkiLength = 0;

    if (NT_SUCCESS(BlorgTlsExtractSpkiFromCertificate(certificate, length, &spki, &spkiLength)))
    {
        __CPROVER_assert(spki >= certificate && spki < certificate + length,
            "the key starts inside the certificate");
        __CPROVER_assert(spkiLength >= 2 && spkiLength <= (ULONG)(certificate + length - spki),
            "the key ends inside the certificate");
        __CPROVER_assert(0x30 == *spki, "the key is a SEQUENCE");
        REACHED("a key was found");
    }
    else
    {
        REACHED("a certificate was refused");
    }
}

//
// Copies r and s, whose lengths the server chose, into a fixed 64 bytes.
// The property is that neither the reads nor those writes go out of bounds.
//
void TlsCertificateVerifyHarness(void)
{
    UCHAR message[VERIFY_HARNESS_BYTES];
    UCHAR signature[64];

    ULONG length;
    __CPROVER_assume(length <= VERIFY_HARNESS_BYTES);

    if (NT_SUCCESS(BlorgTlsParseCertificateVerifyMessage(message, length, signature)))
    {
        REACHED("a signature was read");
    }
    else
    {
        REACHED("a message was refused");
    }
}
