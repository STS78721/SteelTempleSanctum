#include "net.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#else
#include <curl/curl.h>
#endif

namespace sanctum {

#ifdef _WIN32

static const wchar_t *kAgent = L"SteelTemple-Sanctum/0.2";

static std::wstring wide(const std::string &s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n ? n - 1 : 0, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

static std::string narrow(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n ? n - 1 : 0, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

static std::string last_error(const char *what) {
    char b[128];
    SDL_snprintf(b, sizeof b, "%s failed (error %lu)", what, GetLastError());
    return b;
}

// one request: session, connection and request handles, closed together
struct Req {
    HINTERNET ses = nullptr, con = nullptr, req = nullptr;
    ~Req() {
        if (req) WinHttpCloseHandle(req);
        if (con) WinHttpCloseHandle(con);
        if (ses) WinHttpCloseHandle(ses);
    }
    // opens url with GET and the extra headers; returns "" or why
    std::string open(const std::string &url, const std::wstring &headers) {
        std::wstring w = wide(url);
        URL_COMPONENTS u{};
        u.dwStructSize = sizeof u;
        wchar_t host[256], path[2048];
        u.lpszHostName = host, u.dwHostNameLength = 256;
        u.lpszUrlPath = path, u.dwUrlPathLength = 2048;
        if (!WinHttpCrackUrl(w.c_str(), 0, 0, &u)) return last_error("reading the address");
        ses = WinHttpOpen(kAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses) return last_error("WinHttpOpen");
        DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
        WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof protos);
        WinHttpSetTimeouts(ses, 10000, 15000, 30000, 60000);
        con = WinHttpConnect(ses, host, u.nPort, 0);
        if (!con) return last_error("connecting");
        req = WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
        if (!req) return last_error("opening the request");
        if (!WinHttpSendRequest(req, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                                headers.empty() ? 0 : (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(req, nullptr))
            return "no connection to GitHub";
        return {};
    }
    int status() {
        DWORD s = 0, n = sizeof s;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &s, &n,
                            WINHTTP_NO_HEADER_INDEX);
        return (int)s;
    }
    std::string header(const wchar_t *name) {
        wchar_t buf[512];
        DWORD n = sizeof buf;
        if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, name, buf, &n, WINHTTP_NO_HEADER_INDEX)) return {};
        return narrow(buf);
    }
};

HttpResult http_get(const std::string &url, const std::string &etag) {
    HttpResult r;
    Req q;
    std::wstring h = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    if (!etag.empty()) h += L"If-None-Match: " + wide(etag) + L"\r\n";
    r.error = q.open(url, h);
    if (!r.error.empty()) return r;
    r.status = q.status();
    r.etag = q.header(L"ETag");
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(q.req, &avail) || !avail) break;
        size_t at = r.body.size();
        r.body.resize(at + avail);
        DWORD got = 0;
        if (!WinHttpReadData(q.req, r.body.data() + at, avail, &got)) break;
        r.body.resize(at + got);
    }
    if (r.status == 403 || r.status == 429) r.error = "GitHub's hourly limit reached; trying again later";
    else if (r.status != 200 && r.status != 304) r.error = "GitHub answered " + std::to_string(r.status);
    return r;
}

std::string http_download(const std::string &url, const std::string &path, long long expected,
                          const std::function<void(long long, long long)> &progress, const std::atomic<bool> &cancel) {
    long long have = 0;
    SDL_PathInfo info;
    if (SDL_GetPathInfo(path.c_str(), &info)) have = (long long)info.size;
    if (expected > 0 && have == expected) { progress(have, expected); return {}; }   // already complete
    if (expected > 0 && have > expected) { SDL_RemovePath(path.c_str()); have = 0; }

    Req q;
    std::wstring h;
    if (have > 0) h = L"Range: bytes=" + std::to_wstring(have) + L"-\r\n";
    std::string err = q.open(url, h);
    if (!err.empty()) return err;
    int st = q.status();
    if (st == 200) have = 0;                     // the server sent it all again
    else if (st != 206) return "the download answered " + std::to_string(st);

    FILE *f = _wfopen(wide(path).c_str(), have ? L"ab" : L"wb");
    if (!f) return "cannot write " + path;
    long long total = expected > 0 ? expected : 0, done = have;
    std::vector<char> buf(1 << 20);
    Uint64 last = 0;
    std::string why;
    for (;;) {
        if (cancel) { why = "cancelled"; break; }
        DWORD got = 0;
        if (!WinHttpReadData(q.req, buf.data(), (DWORD)buf.size(), &got)) { why = "the connection dropped"; break; }
        if (!got) break;
        if (fwrite(buf.data(), 1, got, f) != got) { why = "the disk is full"; break; }
        done += got;
        Uint64 now = SDL_GetTicks();
        if (now - last > 100) { progress(done, total); last = now; }
    }
    fclose(f);
    progress(done, total);
    if (why.empty() && expected > 0 && done != expected) why = "the download ended early";
    return why;
}

std::string sha256_file(const std::string &path, const std::atomic<bool> &cancel) {
    FILE *f = _wfopen(wide(path).c_str(), L"rb");
    if (!f) return {};
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string out;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        std::vector<unsigned char> buf(1 << 20);
        size_t n;
        bool ok = true;
        while ((n = fread(buf.data(), 1, buf.size(), f)) > 0)
            if (cancel || BCryptHashData(hash, buf.data(), (ULONG)n, 0)) { ok = false; break; }
        unsigned char d[32];
        if (ok && BCryptFinishHash(hash, d, 32, 0) == 0) {
            out = "sha256:";
            for (unsigned char c : d) {
                char x[3];
                SDL_snprintf(x, 3, "%02x", c);
                out += x;
            }
        }
    }
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    fclose(f);
    return out;
}

#else  // Linux / POSIX (libcurl + built-in FIPS 180-4 SHA-256)

static void curl_init_once() {
    static bool done = []() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        return true;
    }();
    (void)done;
}

static size_t curl_write_str(char *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t n = size * nmemb;
    ((std::string *)userdata)->append(ptr, n);
    return n;
}

static size_t curl_header_etag(char *buf, size_t size, size_t nitems, void *userdata) {
    size_t n = size * nitems;
    std::string line(buf, n);
    if (line.size() > 5 && SDL_strncasecmp(line.c_str(), "etag:", 5) == 0) {
        std::string v = line.substr(5);
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(0, 1);
        while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) v.pop_back();
        if (!v.empty()) *(std::string *)userdata = v;
    }
    return n;
}

HttpResult http_get(const std::string &url, const std::string &etag) {
    curl_init_once();
    HttpResult r;
    CURL *c = curl_easy_init();
    if (!c) { r.error = "curl_easy_init failed"; return r; }
    struct curl_slist *hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Accept: application/vnd.github+json");
    hdrs = curl_slist_append(hdrs, "X-GitHub-Api-Version: 2022-11-28");
    if (!etag.empty()) hdrs = curl_slist_append(hdrs, ("If-None-Match: " + etag).c_str());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_USERAGENT, "SteelTemple-Sanctum/1.2");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_str);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, curl_header_etag);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &r.etag);
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) {
        r.error = "no connection to GitHub";
        return r;
    }
    r.status = (int)code;
    if (r.status == 403 || r.status == 429) r.error = "GitHub's hourly limit reached; trying again later";
    else if (r.status != 200 && r.status != 304) r.error = "GitHub answered " + std::to_string(r.status);
    return r;
}

struct DlCtx {
    FILE *f = nullptr;
    long long base = 0;
    long long done = 0;
    long long expected = 0;
    Uint64 last_tick = 0;
    bool write_err = false;
    const std::function<void(long long, long long)> *progress = nullptr;
    const std::atomic<bool> *cancel = nullptr;
};

static size_t curl_write_dl(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *ctx = (DlCtx *)userdata;
    if (ctx->cancel && *ctx->cancel) return 0;
    size_t n = size * nmemb;
    if (fwrite(ptr, 1, n, ctx->f) != n) { ctx->write_err = true; return 0; }
    ctx->done += (long long)n;
    Uint64 now = SDL_GetTicks();
    if (ctx->progress && now - ctx->last_tick > 100) {
        (*ctx->progress)(ctx->done, ctx->expected);
        ctx->last_tick = now;
    }
    return n;
}

static int curl_xfer_cb(void *userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto *ctx = (DlCtx *)userdata;
    if (ctx->cancel && *ctx->cancel) return 1;
    if (dltotal > 0 && ctx->expected <= 0) ctx->expected = ctx->base + (long long)dltotal;
    (void)dlnow;
    return 0;
}

std::string http_download(const std::string &url, const std::string &path, long long expected,
                          const std::function<void(long long, long long)> &progress, const std::atomic<bool> &cancel) {
    curl_init_once();
    long long have = 0;
    SDL_PathInfo info{};
    if (SDL_GetPathInfo(path.c_str(), &info)) have = (long long)info.size;
    if (expected > 0 && have == expected) { progress(have, expected); return {}; }
    if (expected > 0 && have > expected) { SDL_RemovePath(path.c_str()); have = 0; }

    FILE *f = fopen(path.c_str(), have > 0 ? "ab" : "wb");
    if (!f) return "cannot write " + path;

    CURL *c = curl_easy_init();
    if (!c) { fclose(f); return "curl_easy_init failed"; }

    DlCtx ctx;
    ctx.f = f;
    ctx.base = have;
    ctx.done = have;
    ctx.expected = expected > 0 ? expected : 0;
    ctx.progress = &progress;
    ctx.cancel = &cancel;

    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_USERAGENT, "SteelTemple-Sanctum/1.2");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    if (have > 0) curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)have);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_dl);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_xfer_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &ctx);

    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    fclose(f);
    progress(ctx.done, ctx.expected);

    if (cancel) return "cancelled";
    if (ctx.write_err) return "the disk is full";
    if (rc != CURLE_OK) {
        if (code >= 400) return "the download answered " + std::to_string(code);
        return "the connection dropped";
    }
    if (expected > 0 && ctx.done != expected) return "the download ended early";
    return {};
}

// Pure C++20 FIPS 180-4 SHA-256 (zero external crypto library dependency)
struct Sha256 {
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    uint64_t total = 0;
    uint8_t buf[64]{};
    size_t len = 0;

    static inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

    void block(const uint8_t b[64]) {
        static const uint32_t K[64] = {
            0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
            0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
            0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
            0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
            0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
            0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
            0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
            0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) | ((uint32_t)b[i * 4 + 2] << 8) | b[i * 4 + 3];
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
        }
        h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    void update(const uint8_t *data, size_t n) {
        total += n;
        while (n > 0) {
            size_t take = 64 - len;
            if (take > n) take = n;
            memcpy(buf + len, data, take);
            len += take; data += take; n -= take;
            if (len == 64) { block(buf); len = 0; }
        }
    }

    void finish(uint8_t out[32]) {
        uint64_t bits = total * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0;
        while (len != 56) update(&zero, 1);
        uint8_t lenb[8];
        for (int i = 0; i < 8; ++i) lenb[i] = (uint8_t)(bits >> (56 - i * 8));
        update(lenb, 8);
        for (int i = 0; i < 8; ++i) {
            out[i * 4 + 0] = (uint8_t)(h[i] >> 24);
            out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
            out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
            out[i * 4 + 3] = (uint8_t)(h[i]);
        }
    }
};

std::string sha256_file(const std::string &path, const std::atomic<bool> &cancel) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return {};
    Sha256 sha;
    std::vector<uint8_t> buf(1 << 20);
    size_t n;
    bool ok = true;
    while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) {
        if (cancel) { ok = false; break; }
        sha.update(buf.data(), n);
    }
    fclose(f);
    if (!ok) return {};
    uint8_t d[32];
    sha.finish(d);
    std::string out = "sha256:";
    for (uint8_t c : d) {
        char x[3];
        SDL_snprintf(x, 3, "%02x", c);
        out += x;
    }
    return out;
}
#endif

}  // namespace sanctum
