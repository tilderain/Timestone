#if defined(_WIN32) && !defined(SANITIZE_LOG_CLI)
#include "../pch.h"
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif
#include "sanitize_log.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {
using View = std::string_view;

// The export keeps every line and takes out what says who or where someone
// is: player and lobby names, Steam and lobby IDs, a path's folders outside
// the ones everybody has, IP addresses, the ping-location list and the
// command line.

bool IsDigit(char c) { return c >= '0' && c <= '9'; }
bool IsAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool IsAlnum(char c) { return IsDigit(c) || IsAlpha(c); }
bool IsHex(char c) { return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// Hardware names come from drivers. One with a path, an address or a long
// number in it is replaced.
bool SafeModel(View name)
{
    if (name.empty() || name.size() > 256 || name.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 ()[]-_.+,@&") != View::npos)
        return false;
    unsigned digits = 0, dots = 0;
    for (size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '@' && (i == 0 || name[i - 1] != ' ' || i + 1 == name.size() || name[i + 1] != ' ')) return false;
        if (c == '.' && ++dots >= 3) return false;
        digits = IsDigit(c) ? digits + 1 : 0;
        if (digits >= 12) return false;
    }
    return true;
}

// Player names the log gives away in lines of a known shape; Scrub then takes
// them out of every other line too. A replay is named date_time_A_vs_B_Pn.
void CollectNames(View line, std::vector<std::string>& names)
{
    auto add = [&](View name) {
        if (name.size() < 3 || name.size() > 64) return;
        for (const auto& known : names) if (known == name) return;
        names.emplace_back(name);
    };
    auto between = [&](View prefix, View suffix) {
        if (!line.starts_with(prefix)) return;
        const auto end = line.rfind(suffix);
        if (end != View::npos && end >= prefix.size()) add(line.substr(prefix.size(), end - prefix.size()));
    };
    between("SteamLobby: peer connected username=\"", "\" steamid=");
    between("LobbyFlow: launching match vs ", " as P");
    between("SteamLobby: Connected to ", " [");
    const auto versus = line.find("_vs_");
    if (versus == View::npos) return;
    auto start = line.find_last_of(" \"\\/", versus);
    start = start == View::npos ? 0 : start + 1;
    View left = line.substr(start, versus - start), right = line.substr(versus + 4);
    right = right.substr(0, right.find_first_of(" \""));
    for (int part = 0; part < 2; ++part) {          // the date and the time
        const auto cut = left.find('_');
        if (cut == View::npos) break;
        left.remove_prefix(cut + 1);
    }
    if (const auto side = right.rfind("_P"); side != View::npos) right = right.substr(0, side);
    add(left);
    add(right);
}

// Lines whose free text has a known place.
bool RewriteLine(View line, std::string& out)
{
    auto fixed = [&](View prefix, View rest) {
        if (!line.starts_with(prefix)) return false;
        out.assign(prefix).append(rest);
        return true;
    };
    auto middle = [&](View prefix, View suffix, View put) {
        if (!line.starts_with(prefix)) return false;
        const auto end = line.rfind(suffix);
        out.assign(prefix).append(put);
        if (end != View::npos && end >= prefix.size()) out.append(line.substr(end));
        return true;
    };
    auto hardware = [&](View prefix, View suffix) {
        if (!line.starts_with(prefix)) return false;
        const auto end = line.rfind(suffix);
        if (end != View::npos && end >= prefix.size() &&
            SafeModel(line.substr(prefix.size(), end - prefix.size()))) out.assign(line);
        else middle(prefix, suffix, "<name>");
        return true;
    };
    if (fixed("UMVC3Hook: Raw Command Line:", " <removed>") ||
        fixed("SteamLobby: published ping location ", "<removed>") ||
        fixed("UMVC3Hook: Auto-connecting to host ", "<removed>") ||
        fixed("UMVC3Hook: Failed to resolve address ", "<removed>") ||
        fixed("SteamLobby: Connected to ", "<name>") ||
        middle("SteamLobby: peer connected username=", " steamid=", "<name>") ||
        middle("LobbyFlow: launching match vs ", " as P", "<name>") ||
        middle("LocalLobby: test lobby enabled (", ", id=", "<name>") ||
        hardware("Input: controller \"", "\" ") ||
        hardware("Environment: processor \"", "\" logical cores=") ||
        hardware("D3D9Ex: adapter \"", "\" driver "))
        return true;
    if (line.starts_with("LobbyRoom:   ")) {
        const auto open = line.find('"'), close = line.rfind('"');
        if (open == View::npos || close == open) return false;
        out.assign(line.substr(0, open + 1)).append("<lobby>").append(line.substr(close));
        return true;
    }
    return false;
}

// Where `part` first occurs in `text` whatever the case, or npos.
size_t FindNoCase(View text, View part)
{
    for (size_t at = 0; at + part.size() <= text.size(); ++at) {
        size_t i = 0;
        while (i < part.size() && (IsAlpha(part[i]) ? (text[at + i] | 32) == (part[i] | 32)
                                                    : text[at + i] == part[i])) ++i;
        if (i == part.size()) return at;
    }
    return View::npos;
}

// A path keeps its folders only where everybody's are the same: Windows,
// Program Files, ProgramData, an account's AppData (the account's name
// replaced) and a Steam library from steamapps\common on. Anywhere else the
// folders become "<path>" and a file's own name stays. A path ends at a
// quote, at ", " or at the line's end, so the text after one is kept as it is.
// A device path (\\?\hid#vid_...) is not a file's and is left alone.
size_t ScrubPath(View text, size_t at, std::string& out)
{
    size_t end = at;
    while (end < text.size() && text[end] != '"' && text[end] != '|' && text[end] != '<' &&
           text[end] != '>' && text[end] != '*' && text[end] != '?' &&
           !(text[end] == ',' && end + 1 < text.size() && text[end + 1] == ' ')) ++end;
    View path = text.substr(at, end - at);
    int open = 0;
    for (char c : path) open += c == '(' ? 1 : c == ')' ? -1 : 0;
    while (open < 0 && !path.empty() && path.back() == ')') {
        path.remove_suffix(1);
        ++open;
    }
    const View root = path.size() > 2 && path[1] == ':' ? path.substr(2) : View{};
    for (View common : {"\\windows\\", "\\program files\\", "\\program files (x86)\\", "\\programdata\\"}) {
        if (FindNoCase(root.substr(0, common.size()), common) != 0) continue;
        out += path;
        return at + path.size();
    }
    if (FindNoCase(root.substr(0, 7), "\\users\\") == 0) {
        const auto name = root.find('\\', 7);
        if (name != View::npos && FindNoCase(root.substr(name, 9), "\\appdata\\") == 0) {
            out.append(path.substr(0, 9)).append("<user>").append(root.substr(name));
            return at + path.size();
        }
    }
    out += "<path>";
    if (const auto steam = FindNoCase(path, "\\steamapps\\common\\"); steam != View::npos) {
        out += path.substr(steam);
        return at + path.size();
    }
    const auto slash = path.find_last_of("\\/");
    if (slash != View::npos) {
        const View file = path.substr(slash + 1);
        const auto up = path.find_last_of("\\/", slash ? slash - 1 : 0);
        const View parent = path.substr(up == View::npos ? 0 : up + 1, slash - (up == View::npos ? 0 : up + 1));
        const auto dot = file.find('.');
        const bool account = FindNoCase(parent, "users") == 0 && parent.size() == 5;
        const bool home = parent == "home";
        if (dot != View::npos && dot + 1 < file.size() && !account && !home) out.append(path.substr(slash, 1)).append(file);
    }
    return at + path.size();
}

// An IPv4 address with an optional port; 0 when `text` does not start with one.
size_t Ipv4Length(View text)
{
    size_t pos = 0;
    for (int group = 0; group < 4; ++group) {
        const size_t start = pos;
        unsigned value = 0;
        while (pos < text.size() && IsDigit(text[pos]) && pos - start < 4) value = value * 10 + (text[pos++] - '0');
        if (pos == start || pos - start > 3 || value > 255) return 0;
        if (group < 3 && (pos == text.size() || text[pos++] != '.')) return 0;
    }
    if (pos < text.size() && (IsAlnum(text[pos]) || text[pos] == '.')) return 0;
    if (pos + 1 < text.size() && text[pos] == ':' && IsDigit(text[pos + 1])) {
        ++pos;
        while (pos < text.size() && IsDigit(text[pos])) ++pos;
    }
    return pos;
}

void Scrub(View text, const std::vector<std::string>& names, std::vector<std::string>& ids,
           std::string& out)
{
    out.clear();
    for (size_t i = 0; i < text.size();) {
        const char c = text[i];
        const bool start = i == 0 || !IsAlnum(text[i - 1]);
        const View rest = text.substr(i);
        if (start && ((IsAlpha(c) && rest.size() > 2 && rest[1] == ':' && rest[2] == '\\') ||
                      (rest.starts_with("\\\\") && !rest.starts_with("\\\\?") && !rest.starts_with("\\\\.")) ||
                      rest.starts_with("/home/") || rest.starts_with("/Users/"))) {
            i = ScrubPath(text, i, out);
            continue;
        }
        if (start) {                                    // a replay's name carries both players'
            const View token = rest.substr(0, rest.find_first_of(" \""));
            if (token.find("_vs_") != View::npos) {
                out += "<replay>";
                i += token.size();
                continue;
            }
            bool named = false;
            for (const auto& name : names) {
                if (!rest.starts_with(name) || (rest.size() > name.size() && IsAlnum(rest[name.size()]))) continue;
                out += "<name>";
                i += name.size();
                named = true;
                break;
            }
            if (named) continue;
        }
        if (IsHex(c) || c == ':') {                     // IPv6: hex groups with a "::" or five colons
            size_t end = i, colons = 0;
            bool digit = false, pair = false;
            for (; end < text.size() && (IsHex(text[end]) || text[end] == ':'); ++end) {
                digit |= IsDigit(text[end]);
                if (text[end] != ':') continue;
                ++colons;
                pair |= end > i && text[end - 1] == ':';
            }
            if (start && digit && (pair || colons >= 5) && end - i >= 5 &&
                (end == text.size() || !IsAlnum(text[end]))) {
                out += "<ip>";
                i = end;
                continue;
            }
        }
        if (IsDigit(c)) {
            // A module's four-part version has the same shape as an address.
            const bool version = text.substr(0, i).ends_with("version=");
            if (const size_t ip = !version && (i == 0 || (!IsAlnum(text[i - 1]) && text[i - 1] != '.'))
                    ? Ipv4Length(rest) : 0) {
                out += "<ip>";
                i += ip;
                continue;
            }
            size_t end = i;
            while (end < text.size() && IsDigit(text[end])) ++end;
            // Steam and lobby IDs are 17 and 18 digits. Each becomes a number of
            // its own, so who is who can still be followed. A 16-digit word of a
            // memory dump is left alone.
            if (end - i >= 17 && c != '0' && start && (end == text.size() || !IsAlnum(text[end]))) {
                const View id = text.substr(i, end - i);
                size_t index = 0;
                while (index < ids.size() && ids[index] != id) ++index;
                if (index == ids.size()) ids.emplace_back(id);
                out.append("<id").append(std::to_string(index + 1)).append(">");
            } else out.append(text.substr(i, end - i));
            i = end;
            continue;
        }
        out += c;
        ++i;
    }
}
}

bool SanitizeLog_Text(std::FILE* source, std::FILE* destination)
{
    std::string log;
    char block[65536];
    for (size_t got; (got = std::fread(block, 1, sizeof(block), source)) != 0;) log.append(block, got);
    if (std::ferror(source)) return false;

    // A line with a NUL in it or longer than any the mod writes is left out.
    auto each = [&](auto&& use) {
        for (size_t at = 0; at < log.size();) {
            auto end = log.find('\n', at);
            if (end == std::string::npos) end = log.size();
            View line{log.data() + at, end - at};
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (!line.empty() && line.size() <= 4096 && line.find('\0') == View::npos) use(line);
            at = end + 1;
        }
    };
    std::vector<std::string> names, ids;
    each([&](View line) { CollectNames(line, names); });
    std::string rewritten, clean;
    bool any = false, failed = false;
    each([&](View line) {
        Scrub(RewriteLine(line, rewritten) ? View{rewritten} : line, names, ids, clean);
        clean += '\n';
        failed |= std::fwrite(clean.data(), 1, clean.size(), destination) != clean.size();
        any = true;
    });
    return any && !failed && std::fflush(destination) == 0;
}

#ifdef SANITIZE_LOG_CLI
int main()
{
    return SanitizeLog_Text(stdin, stdout) ? 0 : 1;
}
#else

bool SanitizeLog_Export(char* path, size_t capacity)
{
    const char* ext = std::strrchr(path, '.');
    if (!ext || _stricmp(ext, ".log") != 0) return false;
    char output[MAX_PATH], temp[MAX_PATH];
    const int length = std::snprintf(output, sizeof(output), "%.*s.sanitized.log", int(ext - path), path);
    if (length < 0 || size_t(length) >= sizeof(output) || size_t(length) >= capacity) return false;
    const int n = std::snprintf(temp, sizeof(temp), "%s.%lu.tmp", output, GetCurrentThreadId());
    if (n < 0 || size_t(n) >= sizeof(temp)) return false;
    auto* source = std::fopen(path, "rb");
    if (!source) return false;
    const int fd = _open(temp, _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
    auto* destination = fd < 0 ? nullptr : _fdopen(fd, "wb");
    const bool ok = destination && SanitizeLog_Text(source, destination);
    std::fclose(source);
    if (!destination) {
        if (fd >= 0) {
            _close(fd);
            DeleteFileA(temp);
        }
        return false;
    }
    if (std::fclose(destination) || !ok || !MoveFileExA(temp, output, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(temp);
        return false;
    }
    std::memcpy(path, output, length + 1);
    return true;
}
#endif
