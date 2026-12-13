#include "../pch.h"
#include "log_upload.h"
#include "gzip_logic.h"
#include "launchmenu_utils.h"
#include "upload_key.h"
#include <atomic>
#include <bcrypt.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <winhttp.h>

extern void HookLogTryWriteFatal(const char* text);

namespace {
// Our own server answers here (a pod in the timestone tenant), not the
// Cloudflare Worker in tools/log_worker.
constexpr const wchar_t* kHost = L"logs.timestone.cloud.2143.me";
constexpr const wchar_t* kPath = L"/v1/upload";
constexpr const wchar_t* kUserAgent = L"Timestone/" UMVC3HOOK_VERSION;
constexpr size_t kLargestFile = 32u << 20;

// 32 hex characters made up on the first upload and kept in Timestone.ini
// ([Diagnostics] InstallId). It says which uploads came from one install and
// nothing about whose it is; deleting the line starts a new one.
bool InstallId(wchar_t* id)
{
    char ini[MAX_PATH] = {}, text[40] = {};
    LaunchMenuUtils::GetSettingsPath(ini, sizeof(ini));
    if (!ini[0]) return false;
    GetPrivateProfileStringA("Diagnostics", "InstallId", "", text, sizeof(text), ini);
    if (std::strlen(text) != 32 || std::strspn(text, "0123456789abcdef") != 32) {
        unsigned char bytes[16];
        if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
        for (unsigned i = 0; i < sizeof(bytes); ++i) std::snprintf(text + i * 2, 3, "%02x", unsigned(bytes[i]));
        WritePrivateProfileStringA("Diagnostics", "InstallId", text, ini);
    }
    for (int i = 0; i <= 32; ++i) id[i] = static_cast<wchar_t>(text[i]);
    return true;
}

bool ReadFile(const char* path, std::vector<uint8_t>& data)
{
    std::FILE* file = std::fopen(path, "rb");
    if (!file) return false;
    uint8_t block[65536];
    for (size_t got; (got = std::fread(block, 1, sizeof(block), file)) != 0 && data.size() <= kLargestFile;)
        data.insert(data.end(), block, block + got);
    const bool ok = !std::ferror(file) && !data.empty() && data.size() <= kLargestFile;
    std::fclose(file);
    return ok;
}
}

namespace {

// --- signing -----------------------------------------------------------------
// The server takes an upload only when it carries an HMAC-SHA256 over the
// canonical string below, keyed by the id in upload_key.h. The key itself is
// not in this repository: CI rewrites upload_key.h from a build secret, and
// without one the file keeps its zeroes and nothing is sent.

bool KeyConfigured()
{
    for (unsigned int i = 0; i < kTimestoneUploadKeyBytes; ++i)
        if (kTimestoneUploadKey[i]) return true;
    return false;
}

void AppendHex(const unsigned char* data, size_t size, std::string& out)
{
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < size; ++i) {
        out.push_back(kHex[data[i] >> 4]);
        out.push_back(kHex[data[i] & 0x0f]);
    }
}

std::string Base64(const unsigned char* data, size_t size)
{
    static const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    encoded.reserve((size + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < size; i += 3) {
        const unsigned long three = (static_cast<unsigned long>(data[i]) << 16) |
                                    (static_cast<unsigned long>(data[i + 1]) << 8) |
                                    static_cast<unsigned long>(data[i + 2]);
        encoded.push_back(kAlphabet[(three >> 18) & 0x3f]);
        encoded.push_back(kAlphabet[(three >> 12) & 0x3f]);
        encoded.push_back(kAlphabet[(three >> 6) & 0x3f]);
        encoded.push_back(kAlphabet[three & 0x3f]);
    }
    const size_t remaining = size - i;
    if (remaining == 2) {
        const unsigned long two = (static_cast<unsigned long>(data[i]) << 16) |
                                  (static_cast<unsigned long>(data[i + 1]) << 8);
        encoded.push_back(kAlphabet[(two >> 18) & 0x3f]);
        encoded.push_back(kAlphabet[(two >> 12) & 0x3f]);
        encoded.push_back(kAlphabet[(two >> 6) & 0x3f]);
        encoded.push_back('=');
    } else if (remaining == 1) {
        const unsigned long one = static_cast<unsigned long>(data[i]) << 16;
        encoded.push_back(kAlphabet[(one >> 18) & 0x3f]);
        encoded.push_back(kAlphabet[(one >> 12) & 0x3f]);
        encoded.push_back('=');
        encoded.push_back('=');
    }
    return encoded;
}

bool Sha256(const unsigned char* data, size_t size, unsigned char (&digest)[32])
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    if (status == 0) status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
    if (status == 0 && size != 0)
        status = BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0);
    if (status == 0) status = BCryptFinishHash(hash, digest, sizeof(digest), 0);
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return status == 0;
}

bool HmacSha256(const unsigned char* key, ULONG keyLength, const unsigned char* data, size_t size,
                unsigned char (&digest)[32])
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
                                                  BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (status == 0)
        status = BCryptCreateHash(algorithm, &hash, nullptr, 0, const_cast<PUCHAR>(key), keyLength, 0);
    if (status == 0 && size != 0)
        status = BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0);
    if (status == 0) status = BCryptFinishHash(hash, digest, sizeof(digest), 0);
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return status == 0;
}

long long NowUnixSeconds()
{
    FILETIME filetime;
    GetSystemTimeAsFileTime(&filetime);
    ULARGE_INTEGER ticks;
    ticks.LowPart = filetime.dwLowDateTime;
    ticks.HighPart = filetime.dwHighDateTime;
    // 100ns ticks since 1601; the unix epoch is 11644473600 seconds later.
    return static_cast<long long>(ticks.QuadPart / 10000000ULL) - 11644473600LL;
}

bool RandomHex(size_t bytes, std::string& out)
{
    std::vector<unsigned char> raw(bytes);
    if (BCryptGenRandom(nullptr, raw.data(), static_cast<ULONG>(raw.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        return false;
    AppendHex(raw.data(), raw.size(), out);
    return true;
}

}

namespace {
constexpr char kSection[] = "Diagnostics", kAutoKey[] = "AutoUploadLogs";
// -2 not read yet, -1 no answer in the ini, 0 off, 1 on.
std::atomic<int> g_auto{-2};

int AutoChoice()
{
    int choice = g_auto.load();
    if (choice != -2) return choice;
    char ini[MAX_PATH] = {};
    LaunchMenuUtils::GetSettingsPath(ini, sizeof(ini));
    choice = ini[0] ? static_cast<int>(GetPrivateProfileIntA(kSection, kAutoKey, -1, ini)) : -1;
    if (choice != 0 && choice != 1) choice = -1;
    g_auto.store(choice);
    return choice;
}
}

bool LogUpload_AutoEnabled()
{
    return AutoChoice() == 1;
}

bool LogUpload_AutoAnswered()
{
    return AutoChoice() != -1;
}

bool LogUpload_SetAuto(bool on)
{
    char ini[MAX_PATH] = {};
    LaunchMenuUtils::GetSettingsPath(ini, sizeof(ini));
    if (!ini[0] || !WritePrivateProfileStringA(kSection, kAutoKey, on ? "1" : "0", ini)) return false;
    g_auto.store(on ? 1 : 0);
    return true;
}

bool LogUpload_SendFile(LogUploadKind kind, const char* sanitizedPath)
{
    // A build without the CI-injected key cannot sign, so it sends nothing
    // rather than an upload the server would refuse anyway. Said once, through
    // the try-lock writer, so the crash path cannot deadlock on the log lock.
    if (!KeyConfigured()) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            HookLogTryWriteFatal("UMVC3Hook: this build has no upload key; log uploads are off\n");
        return false;
    }

    std::vector<uint8_t> text, packed;
    if (!ReadFile(sanitizedPath, text)) return false;
    GzipLogic::Gzip(text.data(), text.size(), packed);

    const char* name = kind == LogUploadKind::Crash ? "crash.log.gz" : "session.log.gz";

    unsigned char digest[32] = {};
    if (!Sha256(packed.data(), packed.size(), digest)) return false;
    std::string sha;
    AppendHex(digest, sizeof(digest), sha);

    std::string nonce;
    if (!RandomHex(16, nonce)) return false;

    const long long now = NowUnixSeconds();
    const long long size = static_cast<long long>(packed.size());
    // Exactly the server's string, byte for byte: the digest and size are of the
    // bytes that are actually sent, which here are the gzipped ones.
    const std::string canonical = std::string("v1\n") + TIMESTONE_UPLOAD_KEY_ID + "\n" +
                                  std::to_string(now) + "\n" + nonce + "\n" + sha + "\n" +
                                  std::to_string(size) + "\n" + name;

    unsigned char mac[32] = {};
    if (!HmacSha256(kTimestoneUploadKey, kTimestoneUploadKeyBytes,
                    reinterpret_cast<const unsigned char*>(canonical.data()), canonical.size(), mac))
        return false;
    const std::string signature = Base64(mac, sizeof(mac));

    std::wstring headers = L"Content-Type: application/gzip\r\nx-timestone-version: " UMVC3HOOK_VERSION L"\r\n";
    wchar_t install[33] = {};
    if (InstallId(install)) {
        headers += L"x-timestone-install: ";
        headers += install;
        headers += L"\r\n";
    }
    const auto add = [&headers](const char* field, const std::string& value) {
        headers.append(field, field + std::strlen(field));
        for (char c : value) headers.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
        headers += L"\r\n";
    };
    add("X-Timestone-Key: ", TIMESTONE_UPLOAD_KEY_ID);
    add("X-Timestone-Time: ", std::to_string(now));
    add("X-Timestone-Nonce: ", nonce);
    add("X-Timestone-Sha256: ", sha);
    add("X-Timestone-Size: ", std::to_string(size));
    add("X-Timestone-Name: ", name);
    add("X-Timestone-Signature: ", signature);

    bool sent = false;
    HINTERNET session = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET connection = nullptr, request = nullptr;
    if (session) {
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
        WinHttpSetTimeouts(session, 5000, 5000, 10000, 15000);
        connection = WinHttpConnect(session, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
    }
    if (connection)
        request = WinHttpOpenRequest(connection, L"POST", kPath, nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    DWORD status = 0, sizeOfStatus = sizeof(status);
    if (request &&
        WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(-1), packed.data(),
                           static_cast<DWORD>(packed.size()), static_cast<DWORD>(packed.size()), 0) &&
        WinHttpReceiveResponse(request, nullptr) &&
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sizeOfStatus, WINHTTP_NO_HEADER_INDEX))
        sent = status == 201;   // the server's answer for a stored upload
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
    return sent;
}

