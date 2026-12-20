#include "../pch.h"
#include "log_upload.h"
#include "gzip_logic.h"
#include "launchmenu_utils.h"
#include "replay.h"
#include <atomic>
#include <bcrypt.h>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>
#include <winhttp.h>

namespace {
// tools/log_worker is what answers here.
constexpr const wchar_t* kHost = L"logs.hero.rehab";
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

namespace {
// One request to the upload address; the answer's status, or 0 for none.
DWORD Request(const wchar_t* verb, const wchar_t* path, const wchar_t* headers,
              const std::vector<uint8_t>& body)
{
    DWORD status = 0, size = sizeof(status);
    HINTERNET session = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET connection = nullptr, request = nullptr;
    if (session) {
        WinHttpSetTimeouts(session, 5000, 5000, 10000, 10000);
        connection = WinHttpConnect(session, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
    }
    if (connection)
        request = WinHttpOpenRequest(connection, verb, path, nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!request ||
        !WinHttpSendRequest(request, headers, headers ? static_cast<DWORD>(-1) : 0,
                            body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<uint8_t*>(body.data()),
                            static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) ||
        !WinHttpReceiveResponse(request, nullptr) ||
        !WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
        status = 0;
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
    return status;
}
}

namespace {
const wchar_t* UploadPath(LogUploadKind kind)
{
    switch (kind) {
    case LogUploadKind::Crash: return L"/upload/crash";
    case LogUploadKind::Desync: return L"/upload/desync";
    case LogUploadKind::CrashReplay: return L"/upload/crashreplay";
    default: return L"/upload/log";
    }
}

// `extra`: more header lines, each ended by "\r\n".
bool Send(LogUploadKind kind, const std::vector<uint8_t>& data, bool manual, const wchar_t* extra = L"")
{
    std::vector<uint8_t> packed;
    GzipLogic::Gzip(data.data(), data.size(), packed);

    wchar_t headers[384] = L"Content-Type: application/gzip\r\nx-timestone-version: " UMVC3HOOK_VERSION L"\r\n";
    wchar_t install[33] = {};
    if (InstallId(install)) {
        wcscat(headers, L"x-timestone-install: ");
        wcscat(headers, install);
        wcscat(headers, L"\r\n");
    }
    wcscat(headers, manual ? L"x-timestone-sent: manual\r\n" : L"x-timestone-sent: auto\r\n");
    wcscat(headers, extra);
    return Request(L"POST", UploadPath(kind), headers, packed) == 200;
}
}

bool LogUpload_Paused(LogUploadKind kind)
{
    return Request(L"GET", UploadPath(kind), WINHTTP_NO_ADDITIONAL_HEADERS, {}) == 503;
}

bool LogUpload_SendFile(LogUploadKind kind, const char* sanitizedPath, bool manual)
{
    std::vector<uint8_t> text;
    return ReadFile(sanitizedPath, text) && Send(kind, text, manual);
}

bool LogUpload_SendReplay(LogUploadKind kind, const char* replayPath, bool manual)
{
    std::vector<uint8_t> file;
    if (!ReadFile(replayPath, file) || file.size() < sizeof(ReplayFileHeader)) return false;
    std::memset(file.data() + offsetof(ReplayFileHeader, names), 0, sizeof(ReplayFileHeader::names));
    // A crashed game's replay is stored beside its crash report, by install.
    if (kind != LogUploadKind::Desync) return Send(LogUploadKind::CrashReplay, file, manual);
    // The match id and the game's number in it go into the stored name, so
    // the two players' files of one game sit side by side.
    ReplayFileHeader header;
    std::memcpy(&header, file.data(), sizeof(header));
    wchar_t match[80] = L"";
    if (header.matchId)
        swprintf(match, 80, L"x-timestone-match: %016llx\r\nx-timestone-game: %u\r\n",
                 static_cast<unsigned long long>(header.matchId), static_cast<unsigned>(header.gameId));
    return Send(LogUploadKind::Desync, file, manual, match);
}
