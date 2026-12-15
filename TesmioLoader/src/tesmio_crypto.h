// tesmio_crypto.h - Header-only Windows CNG SHA-256 and ECDSA P-256 helpers.
//
// Deliberately named tesmio_crypto.h (NOT tesmio_sign.h) so tesmiolauncher.cpp's
// optional #if __has_include("tesmio_sign.h") block stays completely untouched.
// Pure C/C++ compatible, zero CRT heap ownership across DLL boundaries, and
// streaming 64 KB file hashing via process heap (< 256 B stack for /analyze).

#ifndef TESMIO_CRYPTO_H
#define TESMIO_CRYPTO_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#pragma comment(lib, "bcrypt.lib")

#ifdef __cplusplus
#define TSM_CRYPTO_INLINE inline
#else
#define TSM_CRYPTO_INLINE static inline
#endif

#define TSM_CRYPTO_SHA256_BYTES   32u
#define TSM_CRYPTO_ECDSA_XY_BYTES 64u
#define TSM_CRYPTO_ECDSA_RS_BYTES 64u
#define TSM_CRYPTO_SIG_MAGIC_STR  "TSMSIG1"
#define TSM_CRYPTO_SIG_MAGIC_LEN  8u

TSM_CRYPTO_INLINE int TsmCrypto_Sha256Buffer(const void* data, size_t len, unsigned char out32[32])
{
    if (!out32) return 0;
    memset(out32, 0, 32u);
    if (len > 0 && !data) return 0;

    BCRYPT_ALG_HANDLE  hAlg  = NULL;
    BCRYPT_HASH_HANDLE hHash = NULL;
    int                ok    = 0;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, NULL, 0) >= 0)
    {
        if (BCryptCreateHash(hAlg, &hHash, NULL, 0, NULL, 0, 0) >= 0)
        {
            const unsigned char* cur = (const unsigned char*)data;
            size_t rem = len;
            int hashOk = 1;
            while (rem > 0)
            {
                ULONG step = (rem > 0x40000000u) ? 0x40000000u : (ULONG)rem;
                if (BCryptHashData(hHash, (PUCHAR)cur, step, 0) < 0)
                {
                    hashOk = 0;
                    break;
                }
                cur += step;
                rem -= step;
            }
            if (hashOk && BCryptFinishHash(hHash, out32, 32u, 0) >= 0)
            {
                ok = 1;
            }
            BCryptDestroyHash(hHash);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    if (!ok) memset(out32, 0, 32u);
    return ok;
}

TSM_CRYPTO_INLINE int TsmCrypto_Sha256FileW(const wchar_t* path, unsigned char out32[32])
{
    if (!out32) return 0;
    memset(out32, 0, 32u);
    if (!path || !path[0]) return 0;

    HANDLE hFile = CreateFileW(path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return 0;

    const DWORD kChunkBytes = 65536u;
    unsigned char* chunk = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, kChunkBytes);
    if (!chunk)
    {
        CloseHandle(hFile);
        return 0;
    }

    BCRYPT_ALG_HANDLE  hAlg  = NULL;
    BCRYPT_HASH_HANDLE hHash = NULL;
    int                ok    = 0;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, NULL, 0) >= 0)
    {
        if (BCryptCreateHash(hAlg, &hHash, NULL, 0, NULL, 0, 0) >= 0)
        {
            int readOk = 1;
            for (;;)
            {
                DWORD got = 0;
                if (!ReadFile(hFile, chunk, kChunkBytes, &got, NULL))
                {
                    readOk = 0;
                    break;
                }
                if (got == 0) break;
                if (BCryptHashData(hHash, chunk, got, 0) < 0)
                {
                    readOk = 0;
                    break;
                }
            }
            if (readOk && BCryptFinishHash(hHash, out32, 32u, 0) >= 0)
            {
                ok = 1;
            }
            BCryptDestroyHash(hHash);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }

    HeapFree(GetProcessHeap(), 0, chunk);
    CloseHandle(hFile);
    if (!ok) memset(out32, 0, 32u);
    return ok;
}

TSM_CRYPTO_INLINE int TsmCrypto_PathUtf8OrAcpToWide(const char* path, wchar_t* outW, int outCap)
{
    if (!path || !path[0] || !outW || outCap <= 0) return 0;
    outW[0] = L'\0';
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, outW, outCap);
    if (n > 0) return 1;
    n = MultiByteToWideChar(CP_ACP, 0, path, -1, outW, outCap);
    return (n > 0) ? 1 : 0;
}

TSM_CRYPTO_INLINE int TsmCrypto_Sha256FileA(const char* path, unsigned char out32[32])
{
    if (!out32) return 0;
    memset(out32, 0, 32u);
    wchar_t wide[1024];
    if (!TsmCrypto_PathUtf8OrAcpToWide(path, wide, 1024)) return 0;
    return TsmCrypto_Sha256FileW(wide, out32);
}

TSM_CRYPTO_INLINE int TsmCrypto_FormatSha256Hex(const unsigned char sha32[32], char* outHex, size_t outCap)
{
    static const char kHex[17] = "0123456789abcdef";
    if (outHex && outCap > 0) outHex[0] = '\0';
    if (!sha32 || !outHex || outCap < 65u) return 0;
    for (size_t i = 0; i < 32u; ++i)
    {
        unsigned char b = sha32[i];
        outHex[i * 2u]      = kHex[(b >> 4) & 0x0Fu];
        outHex[i * 2u + 1u] = kHex[b & 0x0Fu];
    }
    outHex[64] = '\0';
    return 1;
}

TSM_CRYPTO_INLINE int TsmCrypto_VerifyEcdsaP256Sha256(const unsigned char pubKeyXY64[64],
                                                      const unsigned char sha32[32],
                                                      const unsigned char sigRS64[64])
{
    if (!pubKeyXY64 || !sha32 || !sigRS64) return 0;

    struct TsmEcdsaPubBlob
    {
        BCRYPT_ECCKEY_BLOB hdr;
        unsigned char      xy[64];
    };
    TsmEcdsaPubBlob keyBlob;
    memset(&keyBlob, 0, sizeof(keyBlob));
    keyBlob.hdr.dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
    keyBlob.hdr.cbKey   = 32u;
    memcpy(keyBlob.xy, pubKeyXY64, 64u);

    BCRYPT_ALG_HANDLE hAlg = NULL;
    BCRYPT_KEY_HANDLE hKey = NULL;
    int               ok   = 0;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDSA_P256_ALGORITHM, NULL, 0) >= 0)
    {
        if (BCryptImportKeyPair(hAlg, NULL, BCRYPT_ECCPUBLIC_BLOB,
                                &hKey, (PUCHAR)&keyBlob, (ULONG)sizeof(keyBlob), 0) >= 0)
        {
            if (BCryptVerifySignature(hKey, NULL, (PUCHAR)sha32, 32u,
                                      (PUCHAR)sigRS64, 64u, 0) == 0)
            {
                ok = 1;
            }
            BCryptDestroyKey(hKey);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    return ok;
}

TSM_CRYPTO_INLINE int TsmCrypto_ParseSigSidecarBytes(const unsigned char* buf, size_t len,
                                                     unsigned char outSigRS64[64])
{
    if (!buf || !outSigRS64) return 0;
    static const unsigned char kMagic[8] = { 'T', 'S', 'M', 'S', 'I', 'G', '1', '\0' };

    if (len == 64u)
    {
        memcpy(outSigRS64, buf, 64u);
        return 1;
    }
    if (len == 72u && memcmp(buf, kMagic, 8u) == 0)
    {
        memcpy(outSigRS64, buf + 8u, 64u);
        return 1;
    }
    if (len == 80u && memcmp(buf, kMagic, 8u) == 0)
    {
        unsigned ver = 0;
        unsigned sigLen = 0;
        memcpy(&ver, buf + 8u, 4u);
        memcpy(&sigLen, buf + 12u, 4u);
        if (ver == 1u && sigLen == 64u)
        {
            memcpy(outSigRS64, buf + 16u, 64u);
            return 1;
        }
    }
    return 0;
}

TSM_CRYPTO_INLINE int TsmCrypto_VerifyFileSigSidecarW(const wchar_t* dllPath,
                                                      const unsigned char pubKeyXY64[64])
{
    if (!dllPath || !dllPath[0] || !pubKeyXY64) return 0;

    size_t dllLen = wcslen(dllPath);
    if (dllLen == 0 || dllLen + 5u >= 1024u) return 0;

    wchar_t sigPath[1024] = {0};
    if (_snwprintf_s(sigPath, 1024u, _TRUNCATE, L"%s.sig", dllPath) <= 0) return 0;

    HANDLE hSig = CreateFileW(sigPath, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hSig == INVALID_HANDLE_VALUE) return 0;

    LARGE_INTEGER fsz;
    fsz.QuadPart = 0;
    if (!GetFileSizeEx(hSig, &fsz) || fsz.QuadPart < 64 || fsz.QuadPart > 256)
    {
        CloseHandle(hSig);
        return 0;
    }

    unsigned char rawSig[256];
    DWORD got = 0;
    BOOL rdOk = ReadFile(hSig, rawSig, (DWORD)fsz.QuadPart, &got, NULL);
    CloseHandle(hSig);
    if (!rdOk || got != (DWORD)fsz.QuadPart) return 0;

    unsigned char sigRS[64];
    if (!TsmCrypto_ParseSigSidecarBytes(rawSig, (size_t)got, sigRS)) return 0;

    unsigned char sha32[32];
    if (!TsmCrypto_Sha256FileW(dllPath, sha32)) return 0;

    return TsmCrypto_VerifyEcdsaP256Sha256(pubKeyXY64, sha32, sigRS);
}

TSM_CRYPTO_INLINE int TsmCrypto_VerifyFileSigSidecarA(const char* dllPath,
                                                      const unsigned char pubKeyXY64[64])
{
    if (!dllPath || !dllPath[0] || !pubKeyXY64) return 0;
    wchar_t wide[1024];
    if (!TsmCrypto_PathUtf8OrAcpToWide(dllPath, wide, 1024)) return 0;
    return TsmCrypto_VerifyFileSigSidecarW(wide, pubKeyXY64);
}

TSM_CRYPTO_INLINE int TsmCrypto_GenerateTestKeyAndSignSha256(const unsigned char sha32[32],
                                                             unsigned char outPubXY64[64],
                                                             unsigned char outSigRS64[64])
{
    if (!sha32 || !outPubXY64 || !outSigRS64) return 0;
    memset(outPubXY64, 0, 64u);
    memset(outSigRS64, 0, 64u);

    BCRYPT_ALG_HANDLE hAlg = NULL;
    BCRYPT_KEY_HANDLE hKey = NULL;
    int               ok   = 0;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDSA_P256_ALGORITHM, NULL, 0) >= 0)
    {
        if (BCryptGenerateKeyPair(hAlg, &hKey, 256u, 0) >= 0)
        {
            if (BCryptFinalizeKeyPair(hKey, 0) >= 0)
            {
                unsigned char pubBlob[sizeof(BCRYPT_ECCKEY_BLOB) + 64u];
                memset(pubBlob, 0, sizeof(pubBlob));
                ULONG cbPub = 0;
                ULONG cbSig = 0;
                if (BCryptExportKey(hKey, NULL, BCRYPT_ECCPUBLIC_BLOB,
                                    pubBlob, (ULONG)sizeof(pubBlob), &cbPub, 0) >= 0 &&
                    cbPub == (ULONG)sizeof(pubBlob) &&
                    BCryptSignHash(hKey, NULL, (PUCHAR)sha32, 32u,
                                   outSigRS64, 64u, &cbSig, 0) >= 0 &&
                    cbSig == 64u)
                {
                    memcpy(outPubXY64, pubBlob + sizeof(BCRYPT_ECCKEY_BLOB), 64u);
                    ok = 1;
                }
            }
            BCryptDestroyKey(hKey);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    if (!ok)
    {
        memset(outPubXY64, 0, 64u);
        memset(outSigRS64, 0, 64u);
    }
    return ok;
}

#endif // TESMIO_CRYPTO_H
