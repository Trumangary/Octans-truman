#include "ui_updater.h"
#include "octans_version.h"
#include <stdio.h>
#include <stdlib.h>

namespace octans_ui {

/* 更新源：仅指向本分支自有仓库 Trumangary/Octans-truman。
 * 不再包含上游 s0ng1v/Octans 与 AtomGit 镜像 —— 上游已发布 v2.x 官方安装程序，
 * 若沿用上游清单，本分支的自定义特性会被官方版本覆盖。
 * 回退顺序：raw 主源 → jsDelivr CDN（国内可达性较好）→ Releases REST API。 */
static constexpr const wchar_t *kUrlManifestPrimary = L"https://raw.githubusercontent.com/Trumangary/Octans-truman/main/latest.json";
static constexpr const wchar_t *kUrlManifestCdn     = L"https://cdn.jsdelivr.net/gh/Trumangary/Octans-truman@main/latest.json";
static constexpr const wchar_t *kUrlReleaseApi      = L"https://api.github.com/repos/Trumangary/Octans-truman/releases/latest";
static constexpr const wchar_t *kDefaultPage        = L"https://github.com/Trumangary/Octans-truman/releases/latest";

/* ============================================================================
 * Minimal WinHTTP & CNG BCrypt Dynamic Bindings (ZERO static DLL imports!)
 * ============================================================================ */

typedef LPVOID HINTERNET;
typedef WORD INTERNET_PORT;

static constexpr DWORD kWinHttpAccessDefaultProxy   = 0;
static constexpr DWORD kWinHttpAccessAutomaticProxy = 4;  /* WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY: honors system/Clash proxy */
static constexpr DWORD kWinHttpFlagSecure           = 0x00800000;
static constexpr DWORD kWinHttpQueryStatusCode      = 19;
static constexpr DWORD kWinHttpQueryContentLen      = 5;
static constexpr DWORD kWinHttpQueryFlagNumber      = 0x20000000;
static constexpr DWORD kWinHttpOptionRedirect       = 88; /* WINHTTP_OPTION_REDIRECT_POLICY (63 was DISABLE_FEATURE!) */
static constexpr DWORD kWinHttpRedirectAlways       = 2;  /* WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS */

struct WinHttpUrlComponents {
    DWORD dwStructSize;
    LPWSTR lpszScheme;
    DWORD dwSchemeLength;
    int nScheme;
    LPWSTR lpszHostName;
    DWORD dwHostNameLength;
    INTERNET_PORT nPort;
    LPWSTR lpszUserName;
    DWORD dwUserNameLength;
    LPWSTR lpszPassword;
    DWORD dwPasswordLength;
    LPWSTR lpszUrlPath;
    DWORD dwUrlPathLength;
    LPWSTR lpszExtraInfo;
    DWORD dwExtraInfoLength;
};

struct WinHttpApi {
    HMODULE dll = nullptr;
    HINTERNET (WINAPI *Open)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD) = nullptr;
    BOOL (WINAPI *SetTimeouts)(HINTERNET, int, int, int, int) = nullptr;
    BOOL (WINAPI *CrackUrl)(LPCWSTR, DWORD, DWORD, WinHttpUrlComponents *) = nullptr;
    HINTERNET (WINAPI *Connect)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD) = nullptr;
    HINTERNET (WINAPI *OpenRequest)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD) = nullptr;
    BOOL (WINAPI *SetOption)(HINTERNET, DWORD, LPVOID, DWORD) = nullptr;
    BOOL (WINAPI *SendRequest)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR) = nullptr;
    BOOL (WINAPI *ReceiveResponse)(HINTERNET, LPVOID) = nullptr;
    BOOL (WINAPI *QueryHeaders)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD) = nullptr;
    BOOL (WINAPI *ReadData)(HINTERNET, LPVOID, DWORD, LPDWORD) = nullptr;
    BOOL (WINAPI *CloseHandle)(HINTERNET) = nullptr;

    bool Load() {
        dll = LoadLibraryW(L"winhttp.dll");
        if (!dll) return false;
        Open            = reinterpret_cast<decltype(Open)>(GetProcAddress(dll, "WinHttpOpen"));
        SetTimeouts     = reinterpret_cast<decltype(SetTimeouts)>(GetProcAddress(dll, "WinHttpSetTimeouts"));
        CrackUrl        = reinterpret_cast<decltype(CrackUrl)>(GetProcAddress(dll, "WinHttpCrackUrl"));
        Connect         = reinterpret_cast<decltype(Connect)>(GetProcAddress(dll, "WinHttpConnect"));
        OpenRequest     = reinterpret_cast<decltype(OpenRequest)>(GetProcAddress(dll, "WinHttpOpenRequest"));
        SetOption       = reinterpret_cast<decltype(SetOption)>(GetProcAddress(dll, "WinHttpSetOption"));
        SendRequest     = reinterpret_cast<decltype(SendRequest)>(GetProcAddress(dll, "WinHttpSendRequest"));
        ReceiveResponse = reinterpret_cast<decltype(ReceiveResponse)>(GetProcAddress(dll, "WinHttpReceiveResponse"));
        QueryHeaders    = reinterpret_cast<decltype(QueryHeaders)>(GetProcAddress(dll, "WinHttpQueryHeaders"));
        ReadData        = reinterpret_cast<decltype(ReadData)>(GetProcAddress(dll, "WinHttpReadData"));
        CloseHandle     = reinterpret_cast<decltype(CloseHandle)>(GetProcAddress(dll, "WinHttpCloseHandle"));
        return Open && SetTimeouts && CrackUrl && Connect && OpenRequest &&
               SendRequest && ReceiveResponse && QueryHeaders && ReadData && CloseHandle;
    }

    ~WinHttpApi() {
        if (dll) FreeLibrary(dll);
    }
};

/* Dynamic CNG BCrypt SHA-256 (bcrypt.dll, built into Windows 7/10/11) */
typedef LONG NTSTATUS_T;
typedef PVOID BCRYPT_ALG_HANDLE_T;
typedef PVOID BCRYPT_HASH_HANDLE_T;

static bool ComputeFileSha256Hex(const wchar_t *path, char out_hex[65]) {
    if (!path || !out_hex) return false;
    out_hex[0] = '\0';

    HMODULE bcdll = LoadLibraryW(L"bcrypt.dll");
    if (!bcdll) return false;

    auto pOpenAlg  = reinterpret_cast<NTSTATUS_T(WINAPI *)(BCRYPT_ALG_HANDLE_T *, LPCWSTR, LPCWSTR, ULONG)>(GetProcAddress(bcdll, "BCryptOpenAlgorithmProvider"));
    auto pCloseAlg = reinterpret_cast<NTSTATUS_T(WINAPI *)(BCRYPT_ALG_HANDLE_T, ULONG)>(GetProcAddress(bcdll, "BCryptCloseAlgorithmProvider"));
    auto pGetProp  = reinterpret_cast<NTSTATUS_T(WINAPI *)(PVOID, LPCWSTR, PUCHAR, ULONG, ULONG *, ULONG)>(GetProcAddress(bcdll, "BCryptGetProperty"));
    auto pCreateH  = reinterpret_cast<NTSTATUS_T(WINAPI *)(BCRYPT_ALG_HANDLE_T, BCRYPT_HASH_HANDLE_T *, PUCHAR, ULONG, PUCHAR, ULONG, ULONG)>(GetProcAddress(bcdll, "BCryptCreateHash"));
    auto pHashData = reinterpret_cast<NTSTATUS_T(WINAPI *)(BCRYPT_HASH_HANDLE_T, PUCHAR, ULONG, ULONG)>(GetProcAddress(bcdll, "BCryptHashData"));
    auto pFinishH  = reinterpret_cast<NTSTATUS_T(WINAPI *)(BCRYPT_HASH_HANDLE_T, PUCHAR, ULONG, ULONG)>(GetProcAddress(bcdll, "BCryptFinishHash"));
    auto pDestroyH = reinterpret_cast<NTSTATUS_T(WINAPI *)(BCRYPT_HASH_HANDLE_T)>(GetProcAddress(bcdll, "BCryptDestroyHash"));

    if (!pOpenAlg || !pCloseAlg || !pGetProp || !pCreateH || !pHashData || !pFinishH || !pDestroyH) {
        FreeLibrary(bcdll);
        return false;
    }

    HANDLE fh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        FreeLibrary(bcdll);
        return false;
    }

    bool ok = false;
    BCRYPT_ALG_HANDLE_T alg = nullptr;
    BCRYPT_HASH_HANDLE_T hash = nullptr;
    BYTE *obj_buf = nullptr;

    if (pOpenAlg(&alg, L"SHA256", nullptr, 0) >= 0) {
        DWORD obj_len = 0, cb_res = 0;
        if (pGetProp(alg, L"ObjectLength", reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb_res, 0) >= 0 && obj_len > 0) {
            obj_buf = static_cast<BYTE *>(malloc(obj_len));
            if (obj_buf && pCreateH(alg, &hash, obj_buf, obj_len, nullptr, 0, 0) >= 0) {
                BYTE io[16384];
                DWORD rd = 0;
                bool read_ok = true;
                while (ReadFile(fh, io, sizeof(io), &rd, nullptr)) {
                    if (rd == 0) break;
                    if (pHashData(hash, io, rd, 0) < 0) {
                        read_ok = false;
                        break;
                    }
                }
                BYTE digest[32] = {};
                if (read_ok && pFinishH(hash, digest, sizeof(digest), 0) >= 0) {
                    static const char kHex[] = "0123456789abcdef";
                    for (int i = 0; i < 32; ++i) {
                        out_hex[i * 2]     = kHex[(digest[i] >> 4) & 0x0F];
                        out_hex[i * 2 + 1] = kHex[digest[i] & 0x0F];
                    }
                    out_hex[64] = '\0';
                    ok = true;
                }
            }
        }
    }

    if (hash) pDestroyH(hash);
    if (obj_buf) free(obj_buf);
    if (alg) pCloseAlg(alg, 0);
    CloseHandle(fh);
    FreeLibrary(bcdll);
    return ok;
}

/* ============================================================================
 * Semver & Lightweight JSON Parsing Helpers
 * ============================================================================ */

static void ParseSemverTriple(const char *s, int out[3]) {
    out[0] = out[1] = out[2] = 0;
    if (!s) return;
    while (*s == ' ' || *s == '\t' || *s == 'v' || *s == 'V') ++s;
    for (int i = 0; i < 3 && *s; ++i) {
        int val = 0;
        while (*s >= '0' && *s <= '9') {
            val = val * 10 + (*s - '0');
            ++s;
        }
        out[i] = val;
        if (*s == '.') ++s;
        else break;
    }
}

int CompareSemver(const char *a, const char *b) {
    int va[3], vb[3];
    ParseSemverTriple(a, va);
    ParseSemverTriple(b, vb);
    for (int i = 0; i < 3; ++i) {
        if (va[i] != vb[i]) return (va[i] > vb[i]) ? 1 : -1;
    }
    return 0;
}

static bool JsonExtractString(const char *json, const char *key, char *out, size_t cap) {
    if (!json || !key || !out || cap < 2) return false;
    out[0] = '\0';

    char pat[64];
    _snprintf(pat, sizeof(pat) - 1, "\"%s\"", key);
    pat[sizeof(pat) - 1] = '\0';

    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != ':') return false;
    ++p;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != '\"') return false;
    ++p;

    size_t pos = 0;
    while (*p && *p != '\"' && pos + 1 < cap) {
        if (*p == '\\' && p[1]) {
            ++p;
            if (*p == 'n') out[pos++] = '\n';
            else if (*p == 'r') { /* skip */ }
            else if (*p == 't') out[pos++] = ' ';
            else out[pos++] = *p;
            ++p;
        } else {
            out[pos++] = *p++;
        }
    }
    out[pos] = '\0';
    return pos > 0;
}

static void Utf8ToWide(const char *u8, wchar_t *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = L'\0';
    if (!u8 || !u8[0]) return;
    MultiByteToWideChar(CP_UTF8, 0, u8, -1, out, static_cast<int>(cap));
    out[cap - 1] = L'\0';
}

/* Strip inline Markdown (**bold**, __em__, `code`, [text](url)) into clean plain UTF-8. */
static size_t CleanMarkdownInline(const char *src, size_t len, char *dst, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; i < len && j + 1 < cap; ) {
        if ((src[i] == '*' && i + 1 < len && src[i + 1] == '*') ||
            (src[i] == '_' && i + 1 < len && src[i + 1] == '_')) {
            i += 2;
            continue;
        }
        if (src[i] == '`') {
            ++i;
            continue;
        }
        if (src[i] == '[') {
            const char *close_b = static_cast<const char *>(memchr(src + i + 1, ']', len - i - 1));
            if (close_b && (close_b + 1) < (src + len) && close_b[1] == '(') {
                const char *close_p = static_cast<const char *>(memchr(close_b + 2, ')', static_cast<size_t>((src + len) - (close_b + 2))));
                if (close_p) {
                    size_t l_len = static_cast<size_t>(close_b - (src + i + 1));
                    for (size_t k = 0; k < l_len && j + 1 < cap; ++k) {
                        dst[j++] = src[i + 1 + k];
                    }
                    i = static_cast<size_t>((close_p + 1) - src);
                    continue;
                }
            }
        }
        dst[j++] = src[i++];
    }
    dst[j] = '\0';
    return j;
}

static bool ContainsAnyStr(const char *s, size_t len, const char *const *pats, size_t n_pats) {
    for (size_t p = 0; p < n_pats; ++p) {
        size_t plen = strlen(pats[p]);
        if (plen == 0 || plen > len) continue;
        for (size_t i = 0; i + plen <= len; ++i) {
            if (memcmp(s + i, pats[p], plen) == 0) return true;
        }
    }
    return false;
}

/* Extract human-readable changelog lines from Release Markdown or latest.json notes. */
static void FormatReleaseNotesFromMarkdown(const char *raw, char *out, size_t cap) {
    if (!out || cap < 2) return;
    out[0] = '\0';
    if (!raw || !raw[0]) return;

    size_t out_pos = 0;
    char fallback_title[192] = {};
    char cleaned[512];
    static const char *const kStopHeadings[] = { "\xE8\xB4\xA8\xE9\x87\x8F", "\xE6\xA0\xA1\xE9\xAA\x8C", "SHA", "Quality" };

    const char *p = raw;
    while (*p && out_pos + 8 < cap) {
        const char *nl = strchr(p, '\n');
        size_t raw_len = nl ? static_cast<size_t>(nl - p) : strlen(p);
        while (raw_len > 0 && p[raw_len - 1] == '\r') --raw_len;

        size_t lead = 0;
        while (lead < raw_len && (p[lead] == ' ' || p[lead] == '\t')) ++lead;
        const char *ls = p + lead;
        size_t llen = raw_len - lead;
        while (llen > 0 && (ls[llen - 1] == ' ' || ls[llen - 1] == '\t')) --llen;

        p = nl ? (nl + 1) : (p + raw_len);
        if (llen == 0 || ls[0] == '|') continue;
        if (llen >= 3 && ((ls[0] == '-' && ls[1] == '-' && ls[2] == '-') ||
                          (ls[0] == '*' && ls[1] == '*' && ls[2] == '*') ||
                          (ls[0] == '_' && ls[1] == '_' && ls[2] == '_'))) {
            continue;
        }

        if (ls[0] == '#') {
            if (ContainsAnyStr(ls, llen, kStopHeadings, 4)) break;
            if (!fallback_title[0]) {
                const char *sep = nullptr;
                for (size_t k = 0; k + 3 <= llen; ++k) {
                    if (memcmp(ls + k, "\xE2\x80\x94", 3) == 0) { sep = ls + k + 3; break; }
                    if (memcmp(ls + k, " - ", 3) == 0) { sep = ls + k + 3; break; }
                }
                if (sep) {
                    size_t slen = static_cast<size_t>((ls + llen) - sep);
                    while (slen > 0 && (*sep == ' ' || *sep == '\t')) { ++sep; --slen; }
                    if (slen > 0) CleanMarkdownInline(sep, slen, fallback_title, sizeof(fallback_title));
                }
            }
            continue;
        }

        const char *prefix = "";
        if (llen >= 2 && (ls[0] == '-' || ls[0] == '*') && ls[1] == ' ') {
            ls += 2;
            llen -= 2;
            while (llen > 0 && *ls == ' ') { ++ls; --llen; }
            prefix = (lead >= 2) ? "  \xC2\xB7 " : "\xE2\x80\xA2 ";
        }
        if (llen == 0) continue;

        size_t clen = CleanMarkdownInline(ls, llen, cleaned, sizeof(cleaned));
        if (clen == 0) continue;

        size_t plen = strlen(prefix);
        size_t nl_need = (out_pos > 0) ? 1u : 0u;
        size_t avail = (out_pos + nl_need + plen < cap) ? (cap - 1 - out_pos - nl_need - plen) : 0u;
        if (avail < 4u) break;

        if (nl_need) out[out_pos++] = '\n';
        if (plen > 0) {
            memcpy(out + out_pos, prefix, plen);
            out_pos += plen;
        }
        size_t cpy = (clen < avail) ? clen : avail;
        if (cpy < clen) {
            while (cpy > 0 && (static_cast<unsigned char>(cleaned[cpy]) & 0xC0u) == 0x80u) {
                --cpy;
            }
        }
        memcpy(out + out_pos, cleaned, cpy);
        out_pos += cpy;
        out[out_pos] = '\0';
    }

    if (out_pos == 0 && fallback_title[0]) {
        strncpy(out, fallback_title, cap - 1);
        out[cap - 1] = '\0';
    }
}

uint64_t GetCurrentUnixTimeSec() {
    FILETIME ft = {};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli = {};
    uli.LowPart  = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    /* FILETIME is 100ns intervals since 1601-01-01; Unix epoch offset is 11644473600s. */
    uint64_t sec1601 = uli.QuadPart / 10000000ULL;
    return (sec1601 > 11644473600ULL) ? (sec1601 - 11644473600ULL) : 0ULL;
}

/* ============================================================================
 * WinHTTP GET (Text or Streaming File Download)
 * ============================================================================ */

static HINTERNET OpenWinHttpSession(WinHttpApi &api) {
    HINTERNET hSes = api.Open(L"Octans/" OCTANS_VERSION_WSTR, kWinHttpAccessAutomaticProxy, nullptr, nullptr, 0);
    if (!hSes) {
        hSes = api.Open(L"Octans/" OCTANS_VERSION_WSTR, kWinHttpAccessDefaultProxy, nullptr, nullptr, 0);
    }
    return hSes;
}

static bool HttpGetToBuffer(WinHttpApi &api, const wchar_t *url, char *out_buf, size_t max_bytes, size_t *out_len) {
    if (!url || !url[0] || !out_buf || max_bytes < 2) return false;
    out_buf[0] = '\0';
    if (out_len) *out_len = 0;

    wchar_t host[256] = {};
    wchar_t path[1024] = {};
    WinHttpUrlComponents uc = {};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 1023;
    if (!api.CrackUrl(url, 0, 0, &uc)) return false;

    bool is_https = (uc.nScheme == 2);
    HINTERNET hSes = OpenWinHttpSession(api);
    if (!hSes) return false;
    api.SetTimeouts(hSes, 3500, 3500, 4000, 5000);

    bool ok = false;
    HINTERNET hCon = api.Connect(hSes, host, uc.nPort, 0);
    if (hCon) {
        HINTERNET hReq = api.OpenRequest(hCon, L"GET", path[0] ? path : L"/", nullptr, nullptr, nullptr, is_https ? kWinHttpFlagSecure : 0);
        if (hReq) {
            if (api.SetOption) {
                DWORD redir = kWinHttpRedirectAlways;
                api.SetOption(hReq, kWinHttpOptionRedirect, &redir, sizeof(redir));
            }
            const wchar_t *hdrs = L"Accept: application/json\r\nCache-Control: no-cache\r\n";
            if (api.SendRequest(hReq, hdrs, static_cast<DWORD>(wcslen(hdrs)), nullptr, 0, 0, 0) &&
                api.ReceiveResponse(hReq, nullptr)) {
                DWORD status = 0, slen = sizeof(status);
                api.QueryHeaders(hReq, kWinHttpQueryStatusCode | kWinHttpQueryFlagNumber, nullptr, &status, &slen, nullptr);
                if (status >= 200 && status < 300) {
                    size_t total = 0;
                    DWORD avail = 0;
                    while (total + 1 < max_bytes) {
                        DWORD want = static_cast<DWORD>((max_bytes - 1 - total > 4096) ? 4096 : (max_bytes - 1 - total));
                        if (!api.ReadData(hReq, out_buf + total, want, &avail) || avail == 0) break;
                        total += avail;
                    }
                    out_buf[total] = '\0';
                    if (out_len) *out_len = total;
                    ok = (total > 2);
                }
            }
            api.CloseHandle(hReq);
        }
        api.CloseHandle(hCon);
    }
    api.CloseHandle(hSes);
    return ok;
}

static bool HttpDownloadToFile(
    WinHttpApi &api,
    const wchar_t *url,
    const wchar_t *dest_path,
    UpdateProgressFn cb,
    void *user_ctx
) {
    if (!url || !url[0] || !dest_path || !dest_path[0]) return false;

    wchar_t host[256] = {};
    wchar_t path[1024] = {};
    WinHttpUrlComponents uc = {};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 1023;
    if (!api.CrackUrl(url, 0, 0, &uc)) return false;

    bool is_https = (uc.nScheme == 2);
    HINTERNET hSes = OpenWinHttpSession(api);
    if (!hSes) return false;
    api.SetTimeouts(hSes, 5000, 6000, 15000, 30000);

    bool ok = false;
    HINTERNET hCon = api.Connect(hSes, host, uc.nPort, 0);
    if (hCon) {
        HINTERNET hReq = api.OpenRequest(hCon, L"GET", path[0] ? path : L"/", nullptr, nullptr, nullptr, is_https ? kWinHttpFlagSecure : 0);
        if (hReq) {
            if (api.SetOption) {
                DWORD redir = kWinHttpRedirectAlways;
                api.SetOption(hReq, kWinHttpOptionRedirect, &redir, sizeof(redir));
            }
            if (api.SendRequest(hReq, nullptr, 0, nullptr, 0, 0, 0) &&
                api.ReceiveResponse(hReq, nullptr)) {
                DWORD status = 0, slen = sizeof(status);
                api.QueryHeaders(hReq, kWinHttpQueryStatusCode | kWinHttpQueryFlagNumber, nullptr, &status, &slen, nullptr);
                DWORD content_len = 0, clen_sz = sizeof(content_len);
                api.QueryHeaders(hReq, kWinHttpQueryContentLen | kWinHttpQueryFlagNumber, nullptr, &content_len, &clen_sz, nullptr);

                if (status >= 200 && status < 300) {
                    HANDLE fh = CreateFileW(dest_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (fh != INVALID_HANDLE_VALUE) {
                        BYTE buf[16384];
                        DWORD got = 0;
                        uint64_t total = 0;
                        BYTE first2[2] = { 0, 0 };
                        bool write_ok = true;
                        int last_pct = -1;

                        while (api.ReadData(hReq, buf, sizeof(buf), &got) && got > 0) {
                            if (total == 0 && got >= 2) {
                                first2[0] = buf[0];
                                first2[1] = buf[1];
                            }
                            DWORD wr = 0;
                            if (!WriteFile(fh, buf, got, &wr, nullptr) || wr != got) {
                                write_ok = false;
                                break;
                            }
                            total += got;
                            if (cb) {
                                int pct = (content_len > 0)
                                    ? static_cast<int>((total * 95ULL) / content_len)
                                    : static_cast<int>((total / 32768ULL) % 90ULL);
                                if (pct > 95) pct = 95;
                                if (pct != last_pct) {
                                    last_pct = pct;
                                    cb(pct, false, user_ctx);
                                }
                            }
                        }
                        CloseHandle(fh);
                        /* Sanity: Windows PE installer must start with "MZ" and be >= 100 KB */
                        if (write_ok && total >= 102400ULL && first2[0] == 'M' && first2[1] == 'Z') {
                            ok = true;
                        } else {
                            DeleteFileW(dest_path);
                        }
                    }
                }
            }
            api.CloseHandle(hReq);
        }
        api.CloseHandle(hCon);
    }
    api.CloseHandle(hSes);
    return ok;
}

/* ============================================================================
 * Public Update API
 * ============================================================================ */

static void ExtractSha256FromDigestField(const char *obj_start, char out_sha[65]) {
    if (!obj_start || !out_sha) return;
    const char *obj_end = strchr(obj_start, '}');
    char dig[80] = {};
    if (JsonExtractString(obj_start, "digest", dig, sizeof(dig))) {
        const char *dig_pos = strstr(obj_start, "\"digest\"");
        if (dig_pos && (!obj_end || dig_pos < obj_end)) {
            const char *hex = dig;
            if (_strnicmp(hex, "sha256:", 7) == 0) hex += 7;
            if (strlen(hex) == 64) {
                strncpy(out_sha, hex, 64);
                out_sha[64] = '\0';
            }
        }
    }
}

bool CheckForUpdatesSync(UpdateInfo *out) {
    if (!out) return false;
    *out = {};
    wcsncpy(out->page_cn, kDefaultPage, 255);
    wcsncpy(out->page_global, kDefaultPage, 255);

    WinHttpApi api;
    if (!api.Load()) {
        wcscpy(out->error_msg, L"\u7cfb\u7edf\u7f51\u7edc\u7ec4\u4ef6\u4e0d\u53ef\u7528");
        return false;
    }

    static constexpr size_t kManifestBufCap = 65536;
    static constexpr size_t kNotesRawCap    = 4096;
    static constexpr size_t kNotesFmtCap    = 1024;
    char *alloc_buf = static_cast<char *>(malloc(kManifestBufCap + kNotesRawCap + kNotesFmtCap));
    if (!alloc_buf) return false;
    char *body      = alloc_buf;
    char *notes_raw = alloc_buf + kManifestBufCap;
    char *notes_fmt = notes_raw + kNotesRawCap;
    notes_raw[0] = '\0';
    notes_fmt[0] = '\0';

    bool fetched = false;
    bool is_release_api = false;

    /* 1. 主源：本仓库 main 分支 latest.json（raw） */
    if (HttpGetToBuffer(api, kUrlManifestPrimary, body, kManifestBufCap, nullptr) && strstr(body, "\"version\"")) {
        fetched = true;
        out->used_cn_mirror = false;
    }
    /* 2. 备用：jsDelivr CDN，国内可达性优于 raw.githubusercontent.com */
    if (!fetched && HttpGetToBuffer(api, kUrlManifestCdn, body, kManifestBufCap, nullptr) && strstr(body, "\"version\"")) {
        fetched = true;
        out->used_cn_mirror = true;
    }
    /* 3. 备用：本仓库 Releases REST API */
    if (!fetched && HttpGetToBuffer(api, kUrlReleaseApi, body, kManifestBufCap, nullptr) && strstr(body, "\"tag_name\"")) {
        fetched = true;
        is_release_api = true;
        out->used_cn_mirror = false;
    }

    if (!fetched) {
        free(alloc_buf);
        wcscpy(out->error_msg, L"\u65e0\u6cd5\u8fde\u63a5\u66f4\u65b0\u670d\u52a1\u5668\uff0c\u8bf7\u68c0\u67e5\u7f51\u7edc\u6216\u624b\u52a8\u4e0b\u8f7d");
        return false;
    }

    char ver[32] = {};
    char sha[65] = {};
    char dl_cn[256] = {};
    char dl_gl[256] = {};
    char pg_cn[256] = {};
    char pg_gl[256] = {};

    if (!is_release_api) {
        JsonExtractString(body, "version", ver, sizeof(ver));
        JsonExtractString(body, "notes", notes_raw, kNotesRawCap);
        JsonExtractString(body, "sha256", sha, sizeof(sha));
        JsonExtractString(body, "download_cn", dl_cn, sizeof(dl_cn));
        JsonExtractString(body, "download_global", dl_gl, sizeof(dl_gl));
        JsonExtractString(body, "page_cn", pg_cn, sizeof(pg_cn));
        JsonExtractString(body, "page_global", pg_gl, sizeof(pg_gl));
    } else {
        JsonExtractString(body, "tag_name", ver, sizeof(ver));
        JsonExtractString(body, "body", notes_raw, kNotesRawCap);
        JsonExtractString(body, "html_url", pg_gl, sizeof(pg_gl));
        /* 取首个 .exe 或 .zip 资产的 browser_download_url 及其 sha256 digest；
         * 本分支只发布便携 ZIP，故匹配范围必须包含 .zip。 */
        const char *assets_pos = strstr(body, "\"assets\"");
        const char *scan = assets_pos ? assets_pos : body;
        while ((scan = strstr(scan, "\"browser_download_url\"")) != nullptr) {
            char cand[256] = {};
            if (JsonExtractString(scan, "browser_download_url", cand, sizeof(cand))) {
                if (strstr(cand, ".zip") != nullptr || strstr(cand, ".exe") != nullptr) {
                    strncpy(dl_gl, cand, sizeof(dl_gl) - 1);
                    ExtractSha256FromDigestField(scan, sha);
                    break;
                }
            }
            scan += 22;
        }
    }

    FormatReleaseNotesFromMarkdown(notes_raw, notes_fmt, kNotesFmtCap);
    Utf8ToWide(notes_fmt, out->release_notes, 1024);
    free(alloc_buf);

    if (!ver[0]) {
        wcscpy(out->error_msg, L"\u66f4\u65b0\u6e05\u5355\u89e3\u6790\u5931\u8d25\uff0c\u8bf7\u524d\u5f80\u53d1\u5e03\u9875\u67e5\u770b");
        return false;
    }

    const char *clean_v = ver;
    while (*clean_v == 'v' || *clean_v == 'V') ++clean_v;
    strncpy(out->latest_version, clean_v, sizeof(out->latest_version) - 1);

    /* 清单缺下载地址时，按本仓库命名规范补全（便携 ZIP） */
    if (!dl_gl[0] && !dl_cn[0]) {
        _snprintf(dl_gl, sizeof(dl_gl) - 1,
                  "https://github.com/Trumangary/Octans-truman/releases/download/v%s/Octans-v%s-portable.zip",
                  out->latest_version, out->latest_version);
        dl_gl[sizeof(dl_gl) - 1] = '\0';
    }

    strncpy(out->sha256, sha, sizeof(out->sha256) - 1);
    if (dl_cn[0]) Utf8ToWide(dl_cn, out->download_cn, 256);
    if (dl_gl[0]) Utf8ToWide(dl_gl, out->download_global, 256);
    if (pg_cn[0]) Utf8ToWide(pg_cn, out->page_cn, 256);
    if (pg_gl[0]) Utf8ToWide(pg_gl, out->page_global, 256);

    out->has_update = (CompareSemver(out->latest_version, OCTANS_VERSION_STR) > 0);
    return true;
}

bool DownloadAndVerifyInstallerSync(
    const UpdateInfo &info,
    UpdateProgressFn cb,
    void *user_ctx,
    wchar_t *out_exe_path,
    size_t out_cap,
    wchar_t *err_msg,
    size_t err_cap
) {
    if (!out_exe_path || out_cap < 32) return false;
    out_exe_path[0] = L'\0';
    if (err_msg && err_cap > 0) err_msg[0] = L'\0';

    WinHttpApi api;
    if (!api.Load()) {
        if (err_msg) wcsncpy(err_msg, L"\u7cfb\u7edf\u7f51\u7edc\u7ec4\u4ef6\u4e0d\u53ef\u7528", err_cap - 1);
        return false;
    }

    wchar_t tmp_dir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmp_dir) == 0) {
        if (err_msg) wcsncpy(err_msg, L"\u65e0\u6cd5\u8bbf\u95ee\u4e34\u65f6\u76ee\u5f55", err_cap - 1);
        return false;
    }

    wchar_t ver_w[32] = {};
    Utf8ToWide(info.latest_version[0] ? info.latest_version : "latest", ver_w, 32);
    /* 产物后缀由清单中的下载地址决定：.zip 为便携包，.exe 为安装程序 */
    const bool portable = (info.download_cn[0] && wcsstr(info.download_cn, L".zip") != nullptr) ||
                          (info.download_global[0] && wcsstr(info.download_global, L".zip") != nullptr);
    if (portable) {
        _snwprintf(out_exe_path, out_cap - 1, L"%lsOctans-v%ls-portable.zip", tmp_dir, ver_w);
    } else {
        _snwprintf(out_exe_path, out_cap - 1, L"%lsOctans-Setup-v%ls.exe", tmp_dir, ver_w);
    }
    out_exe_path[out_cap - 1] = L'\0';

    /* 先试清单 download_cn，再回退 download_global */
    bool dl_ok = false;
    if (info.download_cn[0]) {
        dl_ok = HttpDownloadToFile(api, info.download_cn, out_exe_path, cb, user_ctx);
    }
    if (!dl_ok && info.download_global[0]) {
        if (cb) cb(0, false, user_ctx);
        dl_ok = HttpDownloadToFile(api, info.download_global, out_exe_path, cb, user_ctx);
    }

    if (!dl_ok) {
        if (err_msg) wcsncpy(err_msg, L"\u81ea\u52a8\u4e0b\u8f7d\u5931\u8d25\uff0c\u8bf7\u70b9\u51fb\u4e0b\u65b9\u6309\u94ae\u524d\u5f80\u53d1\u5e03\u9875\u624b\u52a8\u4e0b\u8f7d", err_cap - 1);
        return false;
    }

    /* Verify SHA-256 integrity if provided in manifest */
    if (cb) cb(97, true, user_ctx);
    if (strlen(info.sha256) == 64) {
        char actual[65] = {};
        if (!ComputeFileSha256Hex(out_exe_path, actual) || _stricmp(actual, info.sha256) != 0) {
            DeleteFileW(out_exe_path);
            out_exe_path[0] = L'\0';
            if (err_msg) wcsncpy(err_msg, L"\u5b89\u88c5\u5305 SHA256 \u6821\u9a8c\u5931\u8d25\uff0c\u5df2\u4e2d\u6b62\u5b89\u88c5\uff0c\u8bf7\u624b\u52a8\u4e0b\u8f7d", err_cap - 1);
            return false;
        }
    }

    if (cb) cb(100, false, user_ctx);
    return true;
}

bool LaunchSilentInstaller(const wchar_t *exe_path) {
    if (!exe_path || !exe_path[0]) return false;
    HINSTANCE res = ShellExecuteW(
        nullptr,
        L"open",
        exe_path,
        L"/SILENT /NORESTART /CLOSEAPPLICATIONS",
        nullptr,
        SW_SHOWNORMAL
    );
    return reinterpret_cast<intptr_t>(res) > 32;
}

} /* namespace octans_ui */
