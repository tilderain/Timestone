// The client half of the log server's contract: sign a log and post it.
//
// What the server checks, in order: the key id is in its ring, the HMAC over
// the canonical string below matches the bytes it received, the body's digest
// and size are the ones the headers name, the clock is within 15 minutes, the
// nonce has not been used, the name ends .log/.txt/.zip. The same bytes are
// hashed on both sides, so a multipart part is hashed on its own, not with the
// part framing.

#include "upload.h"

#include "rollback_diagnostics.h"
#include "upload_key.h"

#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

extern void HookLog(const char* fmt, ...);
extern void HookLogFlush();
extern void HookLogTryWriteFatal(const char* text);

namespace {

constexpr const wchar_t* kUserAgent = L"Timestone/" UMVC3HOOK_VERSION;
constexpr const wchar_t* kUploadHost = L"logs.timestone.cloud.2143.me";
constexpr const wchar_t* kUploadPath = L"/v1/upload";
constexpr size_t kMaxUploadBytes = 8u * 1024u * 1024u;
// Fixed start of the multipart boundary; random hex is appended so the bytes
// of a log can never be mistaken for framing.
constexpr char kBoundaryPrefix[] = "----timestone";

struct UploadResult {
    bool ok = false;
    DWORD status = 0; // the server's answer, when it answered
    DWORD error = 0;  // the Windows error, when it did not
    char id[64] = {}; // the row the server created
};

// ---------------------------------------------------------------------------
// Encodings
// ---------------------------------------------------------------------------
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

// The name header is percent-encoded; the server decodes it back for the row
// and the stored file name. unreserved characters, as RFC 3986 has them.
std::string PercentEncode(const std::string& text)
{
    static const char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(text.size());
    for (unsigned char c : text) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                                c == '_' || c == '~';
        if (unreserved) {
            encoded.push_back(static_cast<char>(c));
            continue;
        }
        encoded.push_back('%');
        encoded.push_back(kHex[c >> 4]);
        encoded.push_back(kHex[c & 0x0f]);
    }
    return encoded;
}

std::wstring Widen(const std::string& text)
{
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring wide(length > 0 ? length - 1 : 0, L'\0');
    if (length > 1) MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), length);
    return wide;
}

std::string BaseName(const char* path)
{
    const char* base = path ? path : "";
    for (const char* c = base; *c; ++c) {
        if (*c == '\\' || *c == '/') base = c + 1;
    }
    return base;
}

// ---------------------------------------------------------------------------
// Cryptography (CNG, the provider the updater already links)
// ---------------------------------------------------------------------------
bool RandomBytes(unsigned char* buffer, size_t size)
{
    return BCryptGenRandom(nullptr, buffer, static_cast<ULONG>(size),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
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

bool HmacSha256(const unsigned char* key, ULONG keyLength, const unsigned char* data,
                size_t size, unsigned char (&digest)[32])
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
                                                  BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (status == 0)
        status = BCryptCreateHash(algorithm, &hash, nullptr, 0, const_cast<PUCHAR>(key), keyLength,
                                  0);
    if (status == 0 && size != 0)
        status = BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0);
    if (status == 0) status = BCryptFinishHash(hash, digest, sizeof(digest), 0);
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return status == 0;
}

// Unix seconds from the system clock, without the CRT: this also runs inside
// the crash handler.
long long NowUnixSeconds()
{
    FILETIME fileTime = {};
    GetSystemTimeAsFileTime(&fileTime);
    const unsigned long long ticks =
        (static_cast<unsigned long long>(fileTime.dwHighDateTime) << 32) |
        fileTime.dwLowDateTime;
    constexpr unsigned long long kUnixEpochInFileTime = 116444736000000000ULL;
    return static_cast<long long>((ticks - kUnixEpochInFileTime) / 10000000ULL);
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
// A relative name ("Timestone.log") means the game's folder, where both the
// log and this DLL live; the crash handler passes an absolute path.
std::string ResolvePath(const char* path)
{
    std::string given = path ? path : "";
    if (given.empty()) return given;
    if (GetFileAttributesA(given.c_str()) != INVALID_FILE_ATTRIBUTES) return given;
    char resolved[MAX_PATH] = {};
    if (Rollback_ResolveDllPath(resolved, sizeof(resolved), given.c_str()) >= 0)
        return resolved;
    return given;
}

bool ReadWholeFile(const std::string& path, std::vector<unsigned char>& bytes, DWORD& error)
{
    HANDLE file = CreateFileA(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        return false;
    }
    LARGE_INTEGER size = {};
    const BOOL gotSize = GetFileSizeEx(file, &size);
    if (!gotSize || size.QuadPart < 0) {
        error = gotSize ? ERROR_INVALID_DATA : GetLastError();
        CloseHandle(file);
        return false;
    }
    if (static_cast<unsigned long long>(size.QuadPart) > kMaxUploadBytes) {
        error = ERROR_FILE_TOO_LARGE;
        CloseHandle(file);
        return false;
    }
    bytes.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    // The game may still be appending; read what is there now and send that.
    const bool ok = bytes.empty() ||
                    (ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read,
                              nullptr) != FALSE);
    CloseHandle(file);
    if (!ok) {
        const DWORD why = GetLastError();
        error = why ? why : ERROR_READ_FAULT;
        return false;
    }
    if (read < bytes.size()) bytes.resize(read);
    return true;
}

bool JsonStringValue(const std::string& json, const char* key, std::string& value)
{
    const std::string marker = std::string("\"") + key + "\"";
    size_t position = json.find(marker);
    if (position == std::string::npos) return false;
    position = json.find(':', position + marker.size());
    if (position == std::string::npos) return false;
    position = json.find('"', position + 1);
    if (position == std::string::npos) return false;
    value.clear();
    for (size_t i = position + 1; i < json.size(); ++i) {
        const char c = json[i];
        if (c == '\\' && i + 1 < json.size()) {
            value.push_back(json[++i]);
            continue;
        }
        if (c == '"') return true;
        value.push_back(c);
    }
    return false;
}

// ---------------------------------------------------------------------------
// One upload
// ---------------------------------------------------------------------------
UploadResult PostLog(const char* path, const char* reason, unsigned long timeoutMs)
{
    UploadResult result;
    const std::string name = BaseName(path);
    if (name.empty()) {
        result.error = ERROR_INVALID_PARAMETER;
        return result;
    }

    std::vector<unsigned char> file;
    DWORD readError = 0;
    if (!ReadWholeFile(ResolvePath(path), file, readError)) {
        result.error = readError;
        return result;
    }

    unsigned char digest[32] = {};
    if (!Sha256(file.empty() ? nullptr : file.data(), file.size(), digest)) {
        result.error = ERROR_INVALID_DATA;
        return result;
    }
    std::string sha256;
    AppendHex(digest, sizeof(digest), sha256);

    unsigned char nonceBytes[16] = {};
    if (!RandomBytes(nonceBytes, sizeof(nonceBytes))) {
        result.error = ERROR_INVALID_DATA;
        return result;
    }
    std::string nonce;
    AppendHex(nonceBytes, sizeof(nonceBytes), nonce);

    const long long now = NowUnixSeconds();
    const long long size = static_cast<long long>(file.size());
    // Exactly the server's string, byte for byte; both sides hash this.
    const std::string canonical = std::string("v1\n") + TIMESTONE_UPLOAD_KEY_ID + "\n" +
                                  std::to_string(now) + "\n" + nonce + "\n" + sha256 + "\n" +
                                  std::to_string(size) + "\n" + name;

    unsigned char mac[32] = {};
    if (!HmacSha256(kTimestoneUploadKey, kTimestoneUploadKeyBytes,
                    reinterpret_cast<const unsigned char*>(canonical.data()), canonical.size(),
                    mac)) {
        result.error = ERROR_INVALID_DATA;
        return result;
    }
    const std::string signature = Base64(mac, sizeof(mac));

    unsigned char boundaryBytes[16] = {};
    if (!RandomBytes(boundaryBytes, sizeof(boundaryBytes))) {
        result.error = ERROR_INVALID_DATA;
        return result;
    }
    std::string boundary = kBoundaryPrefix;
    AppendHex(boundaryBytes, sizeof(boundaryBytes), boundary);

    // The reason is a word from this file's callers; keep the JSON valid even
    // if one day it is not.
    char cleanReason[32] = {};
    size_t cleanLength = 0;
    for (const char* c = reason ? reason : "manual"; *c && cleanLength + 1 < sizeof(cleanReason);
         ++c) {
        const bool plain = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                           (*c >= '0' && *c <= '9') || *c == '-' || *c == '_';
        cleanReason[cleanLength++] = plain ? *c : '_';
    }
    if (!cleanLength) std::snprintf(cleanReason, sizeof(cleanReason), "manual");

    char meta[256] = {};
    std::snprintf(meta, sizeof(meta), "{\"reason\":\"%s\",\"version\":\"%s\",\"ts\":%lld}",
                  cleanReason, UMVC3HOOK_VERSION, now);

    std::string body;
    body.reserve(file.size() + 512);
    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"meta\"\r\n";
    body += "Content-Type: application/json\r\n\r\n";
    body += meta;
    body += "\r\n--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\"" + name + "\"\r\n";
    body += "Content-Type: application/octet-stream\r\n\r\n";
    if (!file.empty()) body.append(reinterpret_cast<const char*>(file.data()), file.size());
    body += "\r\n--" + boundary + "--\r\n";

    char timeText[32] = {}, sizeText[32] = {};
    std::snprintf(timeText, sizeof(timeText), "%lld", now);
    std::snprintf(sizeText, sizeof(sizeText), "%lld", size);
    std::string headers;
    headers.reserve(512);
    headers += "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
    headers += std::string("X-Timestone-Key: ") + TIMESTONE_UPLOAD_KEY_ID + "\r\n";
    headers += std::string("X-Timestone-Time: ") + timeText + "\r\n";
    headers += "X-Timestone-Nonce: " + nonce + "\r\n";
    headers += "X-Timestone-Sha256: " + sha256 + "\r\n";
    headers += std::string("X-Timestone-Size: ") + sizeText + "\r\n";
    headers += "X-Timestone-Name: " + PercentEncode(name) + "\r\n";
    headers += "X-Timestone-Signature: " + signature + "\r\n";

    HINTERNET session = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session) {
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
        // Clamp the receive wait: a caller cannot ask for an unbounded one.
        const int receiveTimeoutMs = static_cast<int>(timeoutMs > 120000ul ? 120000ul : timeoutMs);
        WinHttpSetTimeouts(session, 8000, 8000, 8000, receiveTimeoutMs);
    }
    HINTERNET connection =
        session ? WinHttpConnect(session, kUploadHost, INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET request =
        connection ? WinHttpOpenRequest(connection, L"POST", kUploadPath, nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        WINHTTP_FLAG_SECURE)
                   : nullptr;
    const DWORD bodySize = static_cast<DWORD>(body.size());
    const std::wstring wideHeaders = Widen(headers);
    const bool sent =
        request && WinHttpSendRequest(request, wideHeaders.c_str(), static_cast<DWORD>(-1),
                                      body.data(), bodySize, bodySize, 0);
    DWORD status = 0, statusSize = sizeof(status);
    const bool answered = sent && WinHttpReceiveResponse(request, nullptr) &&
                          WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE |
                                                          WINHTTP_QUERY_FLAG_NUMBER,
                                              WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                                              WINHTTP_NO_HEADER_INDEX);
    if (!answered) {
        const DWORD why = GetLastError();
        result.error = why ? why : ERROR_INVALID_DATA;
    } else {
        result.status = status;
        result.ok = status == 201;
        std::string answer;
        for (;;) {
            DWORD available = 0, read = 0;
            if (!WinHttpQueryDataAvailable(request, &available) || !available) break;
            if (available > 4096) available = 4096;
            const size_t oldSize = answer.size();
            answer.resize(oldSize + available);
            if (!WinHttpReadData(request, answer.data() + oldSize, available, &read)) break;
            answer.resize(oldSize + read);
            if (answer.size() >= 4096) break;
        }
        std::string id;
        if (JsonStringValue(answer, "id", id)) std::snprintf(result.id, sizeof(result.id), "%s", id.c_str());
    }
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
    return result;
}

const char* DescribeError(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
        return "the log file does not exist";
    case ERROR_FILE_TOO_LARGE:
        return "the log is larger than 8 MiB";
    case ERROR_WINHTTP_TIMEOUT:
        return "the server did not answer in time";
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
    case ERROR_WINHTTP_CANNOT_CONNECT:
        return "the server could not be reached, check the connection and firewall";
    case ERROR_WINHTTP_SECURE_FAILURE:
    case ERROR_WINHTTP_SECURE_CHANNEL_ERROR:
    case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED:
        return "no secure connection; a proxy, antivirus HTTPS scanning or a wrong clock can "
               "cause that";
    default:
        return nullptr;
    }
}

// `flush` for a caller on a thread of its own: the crash handler's thread may
// be inside HookLog, so it logs with the try-lock writer instead.
void Report(const UploadResult& result, bool flush)
{
    char line[320] = {};
    if (result.ok) {
        std::snprintf(line, sizeof(line), "upload: uploaded %s\n",
                      result.id[0] ? result.id : "(no id)");
    } else if (result.status) {
        std::snprintf(line, sizeof(line), "upload: upload failed: %lu\n",
                      static_cast<unsigned long>(result.status));
    } else if (const char* described = DescribeError(result.error)) {
        std::snprintf(line, sizeof(line), "upload: upload failed: %s (Windows error %lu)\n",
                      described, static_cast<unsigned long>(result.error));
    } else {
        std::snprintf(line, sizeof(line), "upload: upload failed: Windows error %lu\n",
                      static_cast<unsigned long>(result.error));
    }
    if (flush) {
        HookLog("%s", line);
        HookLogFlush();
    } else {
        HookLogTryWriteFatal(line);
    }
}

struct AsyncUpload {
    char path[MAX_PATH];
    char reason[32];
};

DWORD WINAPI UploadThread(LPVOID parameter)
{
    AsyncUpload* upload = static_cast<AsyncUpload*>(parameter);
    Report(PostLog(upload->path, upload->reason, 30000), true);
    delete upload;
    return 0;
}

} // namespace

bool Upload_Log(const char* path, const char* reason, unsigned long timeoutMs)
{
    const UploadResult result = PostLog(path, reason, timeoutMs);
    Report(result, false);
    return result.ok;
}

void Upload_LogAsync(const char* path, const char* reason)
{
    // What is buffered is what a reader (and so the server) should get.
    HookLogFlush();
    AsyncUpload* upload = new (std::nothrow) AsyncUpload;
    if (!upload) {
        HookLog("upload: upload failed: out of memory\n");
        return;
    }
    std::snprintf(upload->path, sizeof(upload->path), "%s", path ? path : "");
    std::snprintf(upload->reason, sizeof(upload->reason), "%s", reason ? reason : "manual");
    HANDLE thread = CreateThread(nullptr, 0, UploadThread, upload, 0, nullptr);
    if (!thread) {
        delete upload;
        HookLog("upload: upload failed: no thread for it\n");
        return;
    }
    CloseHandle(thread);
}
