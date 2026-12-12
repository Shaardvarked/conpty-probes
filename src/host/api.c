/* api: the pseudoconsole functions, from kernel32 or from the conpty.dll named by dll=. ShowHide
 * is called through the declaration of the staged package (showhide_abi=BOOL or bool); an
 * unknown declaration is not called. */
#include "common.h"

#include <bcrypt.h>

api_t g_api;

const char *abi_name(int abi)
{
    switch (abi) {
    case ABI_NONE: return "none";
    case ABI_BOOL: return "BOOL";
    case ABI_CBOOL: return "bool";
    }
    return "unknown";
}

int api_load(void)
{
    const char *dll = arg("dll", "");
    const char *abi = arg("showhide_abi", "");
    HMODULE m;

    memset(&g_api, 0, sizeof g_api);
    if (dll[0]) {
        g_api.from_dll = 1;
        MultiByteToWideChar(CP_UTF8, 0, dll, -1, g_api.dll_path, MAX_PATH);
        m = LoadLibraryExW(g_api.dll_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m) {
            g_api.load_err = GetLastError();
            return 0;
        }
        g_api.dll = m;
        g_api.create = (create_fn)(void *)GetProcAddress(m, "ConptyCreatePseudoConsole");
        g_api.close = (close_fn)(void *)GetProcAddress(m, "ConptyClosePseudoConsole");
        g_api.release = (release_fn)(void *)GetProcAddress(m, "ConptyReleasePseudoConsole");
        g_api.resize = (resize_fn)(void *)GetProcAddress(m, "ConptyResizePseudoConsole");
        g_api.clear = (clear_fn)(void *)GetProcAddress(m, "ConptyClearPseudoConsole");
        g_api.showhide = (void *)GetProcAddress(m, "ConptyShowHidePseudoConsole");
        g_api.reparent = (reparent_fn)(void *)GetProcAddress(m, "ConptyReparentPseudoConsole");
        g_api.pack = (pack_fn)(void *)GetProcAddress(m, "ConptyPackPseudoConsole");
        g_api.asuser = (asuser_fn)(void *)GetProcAddress(m, "ConptyCreatePseudoConsoleAsUser");
    } else {
        m = GetModuleHandleW(L"kernel32.dll");
        g_api.create = (create_fn)(void *)GetProcAddress(m, "CreatePseudoConsole");
        g_api.close = (close_fn)(void *)GetProcAddress(m, "ClosePseudoConsole");
        g_api.release = (release_fn)(void *)GetProcAddress(m, "ReleasePseudoConsole");
        g_api.resize = (resize_fn)(void *)GetProcAddress(m, "ResizePseudoConsole");
        g_api.clear = (clear_fn)(void *)GetProcAddress(m, "ClearPseudoConsole");
        g_api.showhide = (void *)GetProcAddress(m, "ShowHidePseudoConsole");
        g_api.reparent = (reparent_fn)(void *)GetProcAddress(m, "ReparentPseudoConsole");
        g_api.asuser = (asuser_fn)(void *)GetProcAddress(m, "CreatePseudoConsoleAsUser");
    }
    if (!g_api.showhide)
        g_api.showhide_abi = ABI_NONE;
    else if (!g_api.from_dll || strcmp(abi, "BOOL") == 0)
        g_api.showhide_abi = ABI_BOOL; /* kernel32 would follow the documented BOOL */
    else if (strcmp(abi, "bool") == 0)
        g_api.showhide_abi = ABI_CBOOL;
    else
        g_api.showhide_abi = ABI_UNKNOWN;
    return g_api.create && g_api.close;
}

int api_has_showhide(void) { return g_api.showhide_abi == ABI_BOOL || g_api.showhide_abi == ABI_CBOOL; }

HRESULT api_showhide(PCON pc, int show)
{
    if (g_api.showhide_abi == ABI_BOOL)
        return ((showhide_BOOL_fn)g_api.showhide)(pc, show ? TRUE : FALSE);
    if (g_api.showhide_abi == ABI_CBOOL)
        return ((showhide_bool_fn)g_api.showhide)(pc, show ? true : false);
    return E_NOTIMPL;
}

void file_version(const WCHAR *path, char *out, size_t n)
{
    DWORD dummy = 0, size = GetFileVersionInfoSizeW(path, &dummy);
    void *data;
    VS_FIXEDFILEINFO *fi = NULL;
    UINT fl = 0;

    snprintf(out, n, "unknown");
    if (!size || !(data = malloc(size)))
        return;
    if (GetFileVersionInfoW(path, 0, size, data) && VerQueryValueW(data, L"\\", (void **)&fi, &fl) && fi)
        snprintf(out, n, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                 HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    free(data);
}

/* SHA-256 of a file as hex; returns 1 on success. */
int file_sha256(const WCHAR *path, char *hex, size_t n)
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    HANDLE f;
    unsigned char buf[65536], digest[32];
    DWORD got;
    int ok = 0, i;

    hex[0] = 0;
    f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0 &&
        BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) == 0) {
        ok = 1;
        while (ReadFile(f, buf, sizeof buf, &got, NULL) && got)
            if (BCryptHashData(h, buf, got, 0) != 0)
                ok = 0;
        if (ok && BCryptFinishHash(h, digest, 32, 0) == 0 && n >= 65) {
            for (i = 0; i < 32; i++)
                snprintf(hex + 2 * i, 3, "%02x", digest[i]);
        } else {
            ok = 0;
        }
    }
    if (h)
        BCryptDestroyHash(h);
    if (alg)
        BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return ok;
}
