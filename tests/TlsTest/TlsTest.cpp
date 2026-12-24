#include <windows.h>
#include <cstdio>
#include <cstring>
#include "..\..\src\Tls.h"
#include "Rfc8448Vectors.h"
#include "../P256Spki.h"

typedef struct _TEST_STATE
{
    int Failures;
} TEST_STATE;

static TEST_STATE Test = { 0 };

static bool CompareBytes(const char* label, const unsigned char* actual, const unsigned char* expected, unsigned long len)
{
    if (memcmp(actual, expected, len) == 0)
    {
        printf("  [PASS] %s (%lu bytes)\n", label, len);
        return true;
    }

    printf("  [FAIL] %s (%lu bytes) -- mismatch\n", label, len);
    printf("    actual:   ");
    for (unsigned long i = 0; i < len; i++) printf("%02x", actual[i]);
    printf("\n    expected: ");
    for (unsigned long i = 0; i < len; i++) printf("%02x", expected[i]);
    printf("\n");
    Test.Failures++;
    return false;
}

static void CheckStatus(const char* label, NTSTATUS status)
{
    if (!NT_SUCCESS(status))
    {
        printf("  [FAIL] %s -- NTSTATUS 0x%08lX\n", label, C_CAST(unsigned long, status));
        Test.Failures++;
    }
}

int main()
{
    if (!NT_SUCCESS(BlorgTlsGlobalInit()))
    {
        printf("BlorgTlsGlobalInit failed\n");
        return 1;
    }

    printf("=== Stage 1: HKDF key schedule + AES-128-GCM vs RFC 8448 ===\n\n");

    unsigned char zero32[32] = { 0 };

    unsigned char emptyHash[TLS_HASH_LEN];
    CheckStatus("BlorgTlsSha256(empty)", BlorgTlsSha256(NULL, 0, emptyHash));
    CompareBytes("empty_hash", emptyHash, Rfc8448.EmptyHash, TLS_HASH_LEN);

    {
        unsigned char buf[196 + 90];
        memcpy(buf, Rfc8448.ClientHello196, sizeof(Rfc8448.ClientHello196));
        memcpy(buf + sizeof(Rfc8448.ClientHello196), Rfc8448.ServerHello90, sizeof(Rfc8448.ServerHello90));
        unsigned char hash[TLS_HASH_LEN];
        CheckStatus("BlorgTlsSha256(ClientHello||ServerHello)", BlorgTlsSha256(buf, sizeof(buf), hash));
        CompareBytes("transcript_hash_ch_sh (recomputed)", hash, Rfc8448.TranscriptHashChSh, TLS_HASH_LEN);
    }

    unsigned char earlySecret[TLS_HASH_LEN];
    CheckStatus("BlorgTlsHkdfExtract(early)", BlorgTlsHkdfExtract(zero32, 32, zero32, 32, earlySecret));
    CompareBytes("early_secret", earlySecret, Rfc8448.EarlySecret, TLS_HASH_LEN);

    unsigned char derivedForHandshake[TLS_HASH_LEN];
    CheckStatus("BlorgTlsHkdfExpandLabel(derived, from early)",
        BlorgTlsHkdfExpandLabel(earlySecret, TLS_HASH_LEN, "derived", emptyHash, TLS_HASH_LEN, TLS_HASH_LEN, derivedForHandshake));
    CompareBytes("derived_for_handshake", derivedForHandshake, Rfc8448.DerivedForHandshake, TLS_HASH_LEN);

    unsigned char handshakeSecret[TLS_HASH_LEN];
    CheckStatus("BlorgTlsHkdfExtract(handshake)",
        BlorgTlsHkdfExtract(derivedForHandshake, TLS_HASH_LEN, Rfc8448.SharedSecretIkm, TLS_HASH_LEN, handshakeSecret));
    CompareBytes("handshake_secret", handshakeSecret, Rfc8448.HandshakeSecret, TLS_HASH_LEN);

    unsigned char clientHsTraffic[TLS_HASH_LEN];
    CheckStatus("BlorgTlsHkdfExpandLabel(c hs traffic)",
        BlorgTlsHkdfExpandLabel(handshakeSecret, TLS_HASH_LEN, "c hs traffic", Rfc8448.TranscriptHashChSh, TLS_HASH_LEN, TLS_HASH_LEN, clientHsTraffic));
    CompareBytes("client_handshake_traffic_secret", clientHsTraffic, Rfc8448.ClientHsTrafficSecret, TLS_HASH_LEN);

    unsigned char serverHsTraffic[TLS_HASH_LEN];
    CheckStatus("BlorgTlsHkdfExpandLabel(s hs traffic)",
        BlorgTlsHkdfExpandLabel(handshakeSecret, TLS_HASH_LEN, "s hs traffic", Rfc8448.TranscriptHashChSh, TLS_HASH_LEN, TLS_HASH_LEN, serverHsTraffic));
    CompareBytes("server_handshake_traffic_secret", serverHsTraffic, Rfc8448.ServerHsTrafficSecret, TLS_HASH_LEN);

    unsigned char derivedForMaster[TLS_HASH_LEN];
    CheckStatus("BlorgTlsHkdfExpandLabel(derived, from handshake)",
        BlorgTlsHkdfExpandLabel(handshakeSecret, TLS_HASH_LEN, "derived", emptyHash, TLS_HASH_LEN, TLS_HASH_LEN, derivedForMaster));
    CompareBytes("derived_for_master", derivedForMaster, Rfc8448.DerivedForMaster, TLS_HASH_LEN);

    unsigned char masterSecret[TLS_HASH_LEN];
    CheckStatus("BlorgTlsHkdfExtract(master)",
        BlorgTlsHkdfExtract(derivedForMaster, TLS_HASH_LEN, zero32, 32, masterSecret));
    CompareBytes("master_secret", masterSecret, Rfc8448.MasterSecret, TLS_HASH_LEN);

    unsigned char serverKey[TLS_KEY_LEN];
    CheckStatus("BlorgTlsHkdfExpandLabel(key)",
        BlorgTlsHkdfExpandLabel(serverHsTraffic, TLS_HASH_LEN, "key", NULL, 0, TLS_KEY_LEN, serverKey));
    CompareBytes("server_hs_write_key", serverKey, Rfc8448.ServerHsWriteKey, TLS_KEY_LEN);

    unsigned char serverIv[TLS_IV_LEN];
    CheckStatus("BlorgTlsHkdfExpandLabel(iv)",
        BlorgTlsHkdfExpandLabel(serverHsTraffic, TLS_HASH_LEN, "iv", NULL, 0, TLS_IV_LEN, serverIv));
    CompareBytes("server_hs_write_iv", serverIv, Rfc8448.ServerHsWriteIv, TLS_IV_LEN);

    unsigned char finishedKey[TLS_HASH_LEN];
    CheckStatus("BlorgTlsHkdfExpandLabel(finished)",
        BlorgTlsHkdfExpandLabel(serverHsTraffic, TLS_HASH_LEN, "finished", NULL, 0, TLS_HASH_LEN, finishedKey));
    CompareBytes("finished_key", finishedKey, Rfc8448.FinishedKey, TLS_HASH_LEN);

    unsigned char transcriptThroughCertVerify[TLS_HASH_LEN];
    {
        unsigned char buf[196 + 90 + 621];
        memcpy(buf, Rfc8448.ClientHello196, sizeof(Rfc8448.ClientHello196));
        memcpy(buf + sizeof(Rfc8448.ClientHello196), Rfc8448.ServerHello90, sizeof(Rfc8448.ServerHello90));
        memcpy(buf + sizeof(Rfc8448.ClientHello196) + sizeof(Rfc8448.ServerHello90), Rfc8448.Payload657, 621);
        CheckStatus("BlorgTlsSha256(transcript through CertificateVerify)",
            BlorgTlsSha256(buf, sizeof(buf), transcriptThroughCertVerify));
    }

    unsigned char finishedMac[TLS_HASH_LEN];
    CheckStatus("BlorgTlsHmacSha256(finished)",
        BlorgTlsHmacSha256(finishedKey, TLS_HASH_LEN, transcriptThroughCertVerify, TLS_HASH_LEN, finishedMac));
    CompareBytes("finished_mac", finishedMac, Rfc8448.FinishedMac, TLS_HASH_LEN);

    unsigned char plaintext[658];
    memcpy(plaintext, Rfc8448.Payload657, sizeof(Rfc8448.Payload657));
    plaintext[657] = 0x16;

    unsigned char aad[5];
    memcpy(aad, Rfc8448.CompleteRecord679, 5);

    unsigned char ciphertext[658];
    unsigned char tag[TLS_TAG_LEN];
    CheckStatus("BlorgTlsAeadEncrypt(server record 0)",
        BlorgTlsAeadEncrypt(Rfc8448.ServerHsWriteKey, Rfc8448.ServerHsWriteIv, 0, aad, 5, plaintext, 658, ciphertext, tag));
    CompareBytes("encrypted record ciphertext", ciphertext, Rfc8448.CompleteRecord679 + 5, 658);
    CompareBytes("encrypted record tag", tag, Rfc8448.CompleteRecord679 + 5 + 658, TLS_TAG_LEN);

    unsigned char decrypted[658];
    CheckStatus("BlorgTlsAeadDecrypt(server record 0)",
        BlorgTlsAeadDecrypt(Rfc8448.ServerHsWriteKey, Rfc8448.ServerHsWriteIv, 0, aad, 5,
            Rfc8448.CompleteRecord679 + 5, 658, Rfc8448.CompleteRecord679 + 5 + 658, decrypted));
    CompareBytes("decrypted plaintext", decrypted, plaintext, 658);

    unsigned char badTag[TLS_TAG_LEN];
    memcpy(badTag, Rfc8448.CompleteRecord679 + 5 + 658, TLS_TAG_LEN);
    badTag[0] ^= 0xFF;
    NTSTATUS tamperStatus = BlorgTlsAeadDecrypt(Rfc8448.ServerHsWriteKey, Rfc8448.ServerHsWriteIv, 0, aad, 5,
        Rfc8448.CompleteRecord679 + 5, 658, badTag, decrypted);
    if (NT_SUCCESS(tamperStatus))
    {
        printf("  [FAIL] tampered-tag decrypt should have failed, returned success\n");
        Test.Failures++;
    }
    else
    {
        printf("  [PASS] tampered-tag decrypt correctly rejected (0x%08lX)\n", C_CAST(unsigned long, tamperStatus));
    }

    printf("\n=== Stage 2: ECDH P-256 (real vector) + ECDSA/DER (self-consistency) ===\n\n");

    unsigned char sharedFromClient[TLS_ECC_COORD_LEN];
    CheckStatus("BlorgTlsEcdhComputeSharedSecret(client side)",
        BlorgTlsEcdhComputeSharedSecret(Rfc8448.P256ClientPrivate, Rfc8448.P256ClientPublic, Rfc8448.P256ServerPublic, sharedFromClient));
    CompareBytes("ECDH shared secret (computed by client)", sharedFromClient, Rfc8448.P256SharedSecretIkm, TLS_ECC_COORD_LEN);

    unsigned char sharedFromServer[TLS_ECC_COORD_LEN];
    CheckStatus("BlorgTlsEcdhComputeSharedSecret(server side)",
        BlorgTlsEcdhComputeSharedSecret(Rfc8448.P256ServerPrivate, Rfc8448.P256ServerPublic, Rfc8448.P256ClientPublic, sharedFromServer));
    CompareBytes("ECDH shared secret (computed by server)", sharedFromServer, Rfc8448.P256SharedSecretIkm, TLS_ECC_COORD_LEN);

    {
        BCRYPT_ALG_HANDLE ecdsaAlg = NULL;
        BCRYPT_KEY_HANDLE ecdsaKey = NULL;
        NTSTATUS status;

        status = BCryptOpenAlgorithmProvider(&ecdsaAlg, BCRYPT_ECDSA_P256_ALGORITHM, NULL, 0);
        CheckStatus("BCryptOpenAlgorithmProvider(ECDSA P256)", status);

        status = BCryptGenerateKeyPair(ecdsaAlg, &ecdsaKey, TLS_ECC_COORD_LEN * 8, 0);
        CheckStatus("BCryptGenerateKeyPair(ECDSA)", status);

        status = BCryptFinalizeKeyPair(ecdsaKey, 0);
        CheckStatus("BCryptFinalizeKeyPair(ECDSA)", status);

        UCHAR pubBlob[sizeof(BCRYPT_ECCKEY_BLOB) + 2 * TLS_ECC_COORD_LEN];
        ULONG pubBlobLen = 0;
        status = BCryptExportKey(ecdsaKey, NULL, BCRYPT_ECCPUBLIC_BLOB, pubBlob, sizeof(pubBlob), &pubBlobLen, 0);
        CheckStatus("BCryptExportKey(ECDSA public)", status);

        unsigned char publicKey[TLS_ECC_PUBKEY_LEN];
        publicKey[0] = 0x04;
        memcpy(publicKey + 1, pubBlob + sizeof(BCRYPT_ECCKEY_BLOB), TLS_ECC_COORD_LEN);
        memcpy(publicKey + 1 + TLS_ECC_COORD_LEN, pubBlob + sizeof(BCRYPT_ECCKEY_BLOB) + TLS_ECC_COORD_LEN, TLS_ECC_COORD_LEN);

        unsigned char testHash[TLS_HASH_LEN];
        CheckStatus("BlorgTlsSha256(test message)", BlorgTlsSha256(reinterpret_cast<const unsigned char*>("stage 2 test"), 12, testHash));

        unsigned char signature[64];
        ULONG sigLen = 0;
        status = BCryptSignHash(ecdsaKey, NULL, testHash, TLS_HASH_LEN, signature, sizeof(signature), &sigLen, 0);
        CheckStatus("BCryptSignHash", status);

        unsigned char der[TLS_SPKI_DER_LEN];
        EncodeP256Spki(publicKey, der);

        unsigned char decodedPublicKey[TLS_ECC_PUBKEY_LEN];
        CheckStatus("BlorgTlsDecodeP256SubjectPublicKeyInfo", BlorgTlsDecodeP256SubjectPublicKeyInfo(der, TLS_SPKI_DER_LEN, decodedPublicKey));
        CompareBytes("SPKI round-trip public key", decodedPublicKey, publicKey, TLS_ECC_PUBKEY_LEN);

        CheckStatus("BlorgTlsEcdsaVerify(real signature)", BlorgTlsEcdsaVerify(decodedPublicKey, testHash, TLS_HASH_LEN, signature));

        unsigned char tamperedSig[64];
        memcpy(tamperedSig, signature, 64);
        tamperedSig[0] ^= 0xFF;
        NTSTATUS verifyTamperedStatus = BlorgTlsEcdsaVerify(decodedPublicKey, testHash, TLS_HASH_LEN, tamperedSig);
        if (NT_SUCCESS(verifyTamperedStatus))
        {
            printf("  [FAIL] tampered-signature verify should have failed, returned success\n");
            Test.Failures++;
        }
        else
        {
            printf("  [PASS] tampered-signature verify correctly rejected (0x%08lX)\n", C_CAST(unsigned long, verifyTamperedStatus));
        }

        unsigned char corruptDer[TLS_SPKI_DER_LEN];
        memcpy(corruptDer, der, TLS_SPKI_DER_LEN);
        corruptDer[6] ^= 0xFF;
        NTSTATUS decodeCorruptStatus = BlorgTlsDecodeP256SubjectPublicKeyInfo(corruptDer, TLS_SPKI_DER_LEN, decodedPublicKey);
        if (NT_SUCCESS(decodeCorruptStatus))
        {
            printf("  [FAIL] corrupted-OID SPKI decode should have failed, returned success\n");
            Test.Failures++;
        }
        else
        {
            printf("  [PASS] corrupted-OID SPKI decode correctly rejected (0x%08lX)\n", C_CAST(unsigned long, decodeCorruptStatus));
        }

        if (ecdsaKey) BCryptDestroyKey(ecdsaKey);
        if (ecdsaAlg) BCryptCloseAlgorithmProvider(ecdsaAlg, 0);
    }

    printf("\n=== %s (%d failure%s) ===\n",
        Test.Failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED",
        Test.Failures, Test.Failures == 1 ? "" : "s");

    return Test.Failures == 0 ? 0 : 1;
}
