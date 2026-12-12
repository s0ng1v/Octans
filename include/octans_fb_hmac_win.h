#ifndef OCTANS_FB_HMAC_WIN_H
#define OCTANS_FB_HMAC_WIN_H

/*
 * On-demand HMAC-SHA256 via bcrypt.dll (no static bcrypt import).
 * Shared by the feedback sender and the unit tests. C and C++ compatible.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stddef.h>

static inline int octans_hmac_sha256(const char *key, size_t key_len,
                                     const unsigned char *msg, size_t msg_len,
                                     unsigned char out[32]) {
    typedef LONG NTSTATUS_T;
    typedef void *BCRYPT_ALG_HANDLE_T;
    typedef void *BCRYPT_HASH_HANDLE_T;

    HMODULE bc;
    NTSTATUS_T (WINAPI *pOpen)(BCRYPT_ALG_HANDLE_T *, LPCWSTR, LPCWSTR, ULONG);
    NTSTATUS_T (WINAPI *pClose)(BCRYPT_ALG_HANDLE_T, ULONG);
    NTSTATUS_T (WINAPI *pCreate)(BCRYPT_ALG_HANDLE_T, BCRYPT_HASH_HANDLE_T *,
                                 unsigned char *, ULONG, unsigned char *, ULONG, ULONG);
    NTSTATUS_T (WINAPI *pHash)(BCRYPT_HASH_HANDLE_T, unsigned char *, ULONG, ULONG);
    NTSTATUS_T (WINAPI *pFinish)(BCRYPT_HASH_HANDLE_T, unsigned char *, ULONG, ULONG);
    NTSTATUS_T (WINAPI *pDestroy)(BCRYPT_HASH_HANDLE_T);

    bc = LoadLibraryW(L"bcrypt.dll");
    if (!bc) return 0;
    pOpen = (NTSTATUS_T (WINAPI *)(BCRYPT_ALG_HANDLE_T *, LPCWSTR, LPCWSTR, ULONG))
        GetProcAddress(bc, "BCryptOpenAlgorithmProvider");
    pClose = (NTSTATUS_T (WINAPI *)(BCRYPT_ALG_HANDLE_T, ULONG))
        GetProcAddress(bc, "BCryptCloseAlgorithmProvider");
    pCreate = (NTSTATUS_T (WINAPI *)(BCRYPT_ALG_HANDLE_T, BCRYPT_HASH_HANDLE_T *,
                                     unsigned char *, ULONG, unsigned char *, ULONG, ULONG))
        GetProcAddress(bc, "BCryptCreateHash");
    pHash = (NTSTATUS_T (WINAPI *)(BCRYPT_HASH_HANDLE_T, unsigned char *, ULONG, ULONG))
        GetProcAddress(bc, "BCryptHashData");
    pFinish = (NTSTATUS_T (WINAPI *)(BCRYPT_HASH_HANDLE_T, unsigned char *, ULONG, ULONG))
        GetProcAddress(bc, "BCryptFinishHash");
    pDestroy = (NTSTATUS_T (WINAPI *)(BCRYPT_HASH_HANDLE_T))
        GetProcAddress(bc, "BCryptDestroyHash");

    if (pOpen && pClose && pCreate && pHash && pFinish && pDestroy) {
        BCRYPT_ALG_HANDLE_T alg = NULL;
        if (pOpen(&alg, L"SHA256", NULL, 0x00000008ul) >= 0) {
            BCRYPT_HASH_HANDLE_T hash = NULL;
            int ok = 0;
            if (pCreate(alg, &hash, NULL, 0, (unsigned char *)key, (ULONG)key_len, 0) >= 0) {
                if (pHash(hash, (unsigned char *)msg, (ULONG)msg_len, 0) >= 0 &&
                    pFinish(hash, out, 32, 0) >= 0) {
                    ok = 1;
                }
                pDestroy(hash);
            }
            pClose(alg, 0);
            FreeLibrary(bc);
            return ok;
        }
    }
    FreeLibrary(bc);
    return 0;
}

#endif /* OCTANS_FB_HMAC_WIN_H */