#include <windows.h>
#include <cstdio>
#include <cstring>
#include "..\..\src\Tls.h"
#include "FuzzSeeds.h"

#define FUZZ_BUF_CAP 4096

typedef struct _FUZZ_RNG
{
    unsigned int State;
} FUZZ_RNG;

static unsigned int FuzzRand(FUZZ_RNG* Rng)
{
    Rng->State ^= Rng->State << 13;
    Rng->State ^= Rng->State >> 17;
    Rng->State ^= Rng->State << 5;
    return Rng->State;
}

static unsigned long Mutate(FUZZ_RNG* Rng, const unsigned char* seed, unsigned long seedLen, unsigned char* buf)
{
    unsigned long len;
    unsigned int roll = FuzzRand(Rng) % 100;

    if (roll < 60)
    {
        int delta = C_CAST(int, FuzzRand(Rng) % 17) - 8;
        long candidate = C_CAST(long, seedLen) + delta;
        len = (candidate < 0) ? 0 : C_CAST(unsigned long, candidate);
    }
    else if (roll < 90)
    {
        len = FuzzRand(Rng) % (seedLen + 1);
    }
    else
    {
        len = FuzzRand(Rng) % FUZZ_BUF_CAP;
    }

    if (len > FUZZ_BUF_CAP) len = FUZZ_BUF_CAP;

    unsigned long copyLen = (len < seedLen) ? len : seedLen;
    memcpy(buf, seed, copyLen);

    if (len > copyLen)
    {
        memset(buf + copyLen, 0, len - copyLen);
    }

    unsigned int numFlips = 1 + (FuzzRand(Rng) % 6);
    for (unsigned int i = 0; i < numFlips && len > 0; i++)
    {
        unsigned long pos = FuzzRand(Rng) % len;
        buf[pos] = C_CAST(unsigned char, FuzzRand(Rng) & 0xFF);
    }

    return len;
}

#define FUZZ_ITERATIONS 200000

int main()
{
    if (!NT_SUCCESS(BlorgTlsGlobalInit()))
    {
        printf("BlorgTlsGlobalInit failed\n");
        return 1;
    }

    printf("=== TLS parser mutation fuzzer (%d iterations/target, ASan-instrumented) ===\n\n", FUZZ_ITERATIONS);

    FUZZ_RNG rng = { 0xC0FFEE01 };

    {
        printf("Fuzzing BlorgTlsParseServerHello...\n");
        static unsigned char buf[FUZZ_BUF_CAP];

        for (unsigned long i = 0; i < FUZZ_ITERATIONS; i++)
        {
            unsigned long len = Mutate(&rng, SeedServerHelloBody, sizeof(SeedServerHelloBody), buf);
            unsigned char randomOut[TLS_HANDSHAKE_RANDOM_LEN];
            unsigned char pubKeyOut[TLS_ECC_PUBKEY_LEN];

            BlorgTlsParseServerHello(buf, len, randomOut, pubKeyOut);

            if (0 == (i % 50000)) printf("  %lu iterations OK\n", i);
        }

        printf("  done: %d iterations, no crash\n\n", FUZZ_ITERATIONS);
    }

    {
        printf("Fuzzing BlorgTlsParseCertificateMessage...\n");
        static unsigned char buf[FUZZ_BUF_CAP];

        for (unsigned long i = 0; i < FUZZ_ITERATIONS; i++)
        {
            unsigned long len = Mutate(&rng, SeedCertificateMessageBody, sizeof(SeedCertificateMessageBody), buf);
            const unsigned char* leafCertOut;
            unsigned long leafCertLenOut;

            BlorgTlsParseCertificateMessage(buf, len, &leafCertOut, &leafCertLenOut);

            if (0 == (i % 50000)) printf("  %lu iterations OK\n", i);
        }

        printf("  done: %d iterations, no crash\n\n", FUZZ_ITERATIONS);
    }

    {
        printf("Fuzzing BlorgTlsExtractSpkiFromCertificate...\n");
        static unsigned char buf[FUZZ_BUF_CAP];

        for (unsigned long i = 0; i < FUZZ_ITERATIONS; i++)
        {
            unsigned long len = Mutate(&rng, SeedLeafCertDer, sizeof(SeedLeafCertDer), buf);
            const unsigned char* spkiOut;
            unsigned long spkiLenOut;

            BlorgTlsExtractSpkiFromCertificate(buf, len, &spkiOut, &spkiLenOut);

            if (0 == (i % 50000)) printf("  %lu iterations OK\n", i);
        }

        printf("  done: %d iterations, no crash\n\n", FUZZ_ITERATIONS);
    }

    {
        printf("Fuzzing BlorgTlsDecodeP256SubjectPublicKeyInfo...\n");
        static unsigned char buf[FUZZ_BUF_CAP];

        for (unsigned long i = 0; i < FUZZ_ITERATIONS; i++)
        {
            unsigned long len = Mutate(&rng, SeedSpkiDer, sizeof(SeedSpkiDer), buf);
            unsigned char pubKeyOut[TLS_ECC_PUBKEY_LEN];

            BlorgTlsDecodeP256SubjectPublicKeyInfo(buf, len, pubKeyOut);

            if (0 == (i % 50000)) printf("  %lu iterations OK\n", i);
        }

        printf("  done: %d iterations, no crash\n\n", FUZZ_ITERATIONS);
    }

    {
        printf("Fuzzing BlorgTlsParseCertificateVerifyMessage...\n");
        static unsigned char buf[FUZZ_BUF_CAP];

        for (unsigned long i = 0; i < FUZZ_ITERATIONS; i++)
        {
            unsigned long len = Mutate(&rng, SeedCertificateVerifyMessageBody, sizeof(SeedCertificateVerifyMessageBody), buf);
            unsigned char sigOut[64];

            BlorgTlsParseCertificateVerifyMessage(buf, len, sigOut);

            if (0 == (i % 50000)) printf("  %lu iterations OK\n", i);
        }

        printf("  done: %d iterations, no crash\n\n", FUZZ_ITERATIONS);
    }

    {
        printf("Fuzzing BlorgTlsAeadDecrypt (ciphertext + tag mutated, key/iv/aad fixed)...\n");
        static unsigned char ctBuf[FUZZ_BUF_CAP];
        unsigned char tagBuf[TLS_TAG_LEN];
        static unsigned char plaintextOut[FUZZ_BUF_CAP];

        for (unsigned long i = 0; i < FUZZ_ITERATIONS; i++)
        {
            unsigned long ctLenMutated = Mutate(&rng, SeedAeadCiphertext, sizeof(SeedAeadCiphertext), ctBuf);

            memcpy(tagBuf, SeedAeadTag, TLS_TAG_LEN);
            unsigned int numFlips = 1 + (FuzzRand(&rng) % 4);
            for (unsigned int f = 0; f < numFlips; f++)
            {
                tagBuf[FuzzRand(&rng) % TLS_TAG_LEN] = C_CAST(unsigned char, FuzzRand(&rng) & 0xFF);
            }

            if (ctLenMutated > sizeof(plaintextOut)) ctLenMutated = C_CAST(unsigned long, sizeof(plaintextOut));

            BlorgTlsAeadDecrypt(SeedAeadKey, SeedAeadIv, 0, SeedAeadAad, sizeof(SeedAeadAad), ctBuf, ctLenMutated, tagBuf, plaintextOut);

            if (0 == (i % 50000)) printf("  %lu iterations OK\n", i);
        }

        printf("  done: %d iterations, no crash\n\n", FUZZ_ITERATIONS);
    }

    printf("=== ALL FUZZ TARGETS SURVIVED %d ITERATIONS EACH (ASan clean) ===\n", FUZZ_ITERATIONS);
    return 0;
}
