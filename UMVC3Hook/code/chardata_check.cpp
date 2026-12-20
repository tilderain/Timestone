// Character data check. See chardata_check.h.
#include "../pch.h"
#include "../imgui/imgui.h"
#include "chardata_check.h"
#include "chardata_stock.h"
#include "framestepper.h"
#include "netplay.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

extern void HookLog(const char* fmt, ...);

namespace {
constexpr uint32_t kMagic = 0x31444843; // "CHD1"
constexpr int kMembers = 6;
constexpr ULONGLONG kWarningMs = 5000;

#pragma pack(push, 1)
struct Packet {
    uint32_t type;  // PACKET_EXTENSION
    uint32_t magic; // kMagic
    int32_t chars[kMembers];   // team 0's three, then team 1's
    int32_t colors[kMembers];  // the archive each is read from as well
    // One a member, then the files all characters share. 0: could not be read.
    uint64_t hashes[kMembers + 1];
};
#pragma pack(pop)

// Game thread only.
Packet g_local{}, g_peer{};
// Whether the peer's values are for the roster this side has booted: the
// same characters in the same colours (a value takes in its colour's archive).
bool SameRoster()
{
    return memcmp(g_local.chars, g_peer.chars, sizeof(g_local.chars)) == 0 &&
           memcmp(g_local.colors, g_peer.colors, sizeof(g_local.colors)) == 0;
}
bool g_localValid = false, g_peerValid = false, g_sent = false, g_compared = false;

enum Warning : int { kNone, kOpponentHasMod, kOpponentLacksMod, kBothDiffer };
// Read where ImGui is drawn.
std::atomic<int> g_warning{kNone};
std::atomic<bool> g_differs{false};
std::atomic<ULONGLONG> g_shownSince{0};

// FNV-1a 64, continued from `hash`.
uint64_t Fnv(uint64_t hash, const void* data, size_t size)
{
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 0x100000001B3ULL;
    }
    return hash;
}

bool ReadAt(HANDLE file, uint64_t offset, void* out, DWORD size)
{
    LARGE_INTEGER at;
    at.QuadPart = static_cast<LONGLONG>(offset);
    DWORD read = 0;
    return SetFilePointerEx(file, at, nullptr, FILE_BEGIN) &&
           ReadFile(file, out, size, &read, nullptr) && read == size;
}

// The resource types that decide how a character plays, as a stock
// NNNN_param.arc holds them, and the motions (animations) of NNNN_cmn.arc.
constexpr uint32_t kGameplayTypes[] = {
    0x5A7E5D8A, // anmchr, anmtdown: the action scripts (walk speeds are here)
    0x227A8048, // atkinfo, and each shot's
    0x5B486CCE, // atkcollision, bodycollision
    0x3C6EA504, // baseact
    0x52A8DBF6, // cmdspatk
    0x28DD8317, // cmdcombo
    0x3C41466B, // status
    0x1DF3E03E, // profile
    0x05500206, // cpuchr
    0x10BE43D4, // shot
    0x141D851F, // shot list
    0x76820D81, // motion
};

struct GameplayFile {
    std::string name;
    uint32_t type, unpacked;
    uint8_t checksum[4];
};

// The gameplay files of one archive. They are looked for in every archive a
// character loads and not only where the game ships them: a moveset mod can
// be one costume archive holding the lot (DMC5 Vergil, 0022_00.arc: anmchr,
// atkinfo, status, the motions and 28 shots beside the model).
// An MT Framework archive is "ARC\0", a version, a count, and one 80-byte
// record a file: a 64-byte name, the type, the packed size, the unpacked
// size in the low 29 bits, and the offset of its zlib stream.
// Nothing is unpacked or read through: a zlib stream ends with the Adler-32
// of what it unpacks to, so a file is its name, type, unpacked size and those
// four bytes. A tool that packs the archive again leaves all of them as they
// were, and only the archive's list and four bytes a file are read.
// (Unpacking and hashing the motions took 25 ms a character.)
// False only for an archive that is there and cannot be read.
bool ListGameplayFiles(const char* path, std::vector<GameplayFile>& files)
{
    constexpr size_t kHeader = 8, kRecord = 80, kName = 64;
    const HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    uint8_t header[kHeader];
    LARGE_INTEGER fileSize{};
    bool ok = GetFileSizeEx(file, &fileSize) && ReadAt(file, 0, header, sizeof(header)) &&
              memcmp(header, "ARC\0", 4) == 0;
    uint16_t count = 0;
    memcpy(&count, header + 6, sizeof(count));
    std::vector<uint8_t> records(static_cast<size_t>(count) * kRecord);
    ok = ok && count && ReadAt(file, kHeader, records.data(), static_cast<DWORD>(records.size()));
    for (size_t i = 0; ok && i < count; ++i) {
        const uint8_t* record = records.data() + i * kRecord;
        uint32_t fields[4]; // type, packed size, unpacked size and flags, offset
        memcpy(fields, record + kName, sizeof(fields));
        if (std::find(std::begin(kGameplayTypes), std::end(kGameplayTypes), fields[0]) ==
            std::end(kGameplayTypes))
            continue;
        std::string name(reinterpret_cast<const char*>(record),
                         strnlen(reinterpret_cast<const char*>(record), kName));
        // An effect's own animation is of the same types and is not the
        // character's, nor is a weapon model's (stock costume archives have
        // those: Hsien-Ko, Dormammu, Ghost Rider).
        if (name.rfind("chr\\", 0) != 0 || name.find("\\effect\\") != std::string::npos ||
            name.find("\\weapon\\") != std::string::npos)
            continue;
        GameplayFile entry{std::move(name), fields[0], fields[2] & 0x1FFFFFFFu, {}};
        // An empty file has no stream to end with one: its four bytes stay zero.
        if (fields[1] >= 6)
            ok = static_cast<uint64_t>(fields[3]) + fields[1] <=
                     static_cast<uint64_t>(fileSize.QuadPart) &&
                 ReadAt(file, static_cast<uint64_t>(fields[3]) + fields[1] - 4, entry.checksum, 4);
        files.push_back(std::move(entry));
    }
    CloseHandle(file);
    return ok;
}

// One value for how a character plays in a colour: the gameplay files of its
// NNNN_param.arc, its NNNN_cmn.arc and that colour's NNNN_CC.arc, in the
// order of their names. 0 if they could not be read.
// Character 0, colour 0 is what all characters share: 0000_00.arc holds the
// common action script and motions (chr\cmn\anmcmn, cpucmn, motion\cmn_l0),
// which is where a mod that changes the game's own rules would be.
uint64_t HashCharacter(int32_t character, int32_t color)
{
    // Hashed once: the files do not change while the game runs.
    static std::unordered_map<uint64_t, uint64_t> cache;
    if (character < 0 || character > 9999 || color < 0 || color > 99) return 0;
    const uint64_t key = static_cast<uint64_t>(character) << 8 | static_cast<uint64_t>(color);
    const auto found = cache.find(key);
    if (found != cache.end()) return found->second;
    char path[MAX_PATH];
    const DWORD length = GetModuleFileNameA(nullptr, path, MAX_PATH);
    char* slash = length && length < MAX_PATH ? strrchr(path, '\\') : nullptr;
    uint64_t hash = 0;
    if (slash) {
        const size_t room = static_cast<size_t>(path + MAX_PATH - slash - 1);
        std::vector<GameplayFile> files;
        bool ok = true;
        const char* const archives[] = {"param", "cmn", nullptr};
        for (const char* archive : archives) {
            if (archive)
                snprintf(slash + 1, room, "nativePCx64\\chr\\archive\\%04d_%s.arc", character, archive);
            else
                snprintf(slash + 1, room, "nativePCx64\\chr\\archive\\%04d_%02d.arc", character, color);
            if (!ListGameplayFiles(path, files)) {
                HookLog("CharData: could not read %s; character %d is not checked\n", path, character);
                ok = false;
                break;
            }
        }
        if (ok && !files.empty()) {
            std::sort(files.begin(), files.end(), [](const GameplayFile& a, const GameplayFile& b) {
                return a.name != b.name ? a.name < b.name
                     : a.type != b.type ? a.type < b.type
                     : memcmp(a.checksum, b.checksum, 4) < 0;
            });
            hash = 0xCBF29CE484222325ULL;
            for (const GameplayFile& entry : files) {
                hash = Fnv(hash, entry.name.data(), entry.name.size());
                hash = Fnv(hash, &entry.type, sizeof(entry.type));
                hash = Fnv(hash, &entry.unpacked, sizeof(entry.unpacked));
                hash = Fnv(hash, entry.checksum, sizeof(entry.checksum));
            }
        }
    }
    cache[key] = hash;
    return hash;
}

bool IsStock(int32_t character, uint64_t hash)
{
    return character >= 0 && character < kStockParamCount && hash == kStockParamHash[character];
}

void Compare()
{
    if (g_compared || !g_localValid || !g_peerValid || !SameRoster()) return;
    g_compared = true;
    bool differs = false, localStock = true, peerStock = true;
    for (int i = 0; i <= kMembers; ++i) {
        const uint64_t mine = g_local.hashes[i], theirs = g_peer.hashes[i];
        if (!mine || !theirs || mine == theirs) continue;
        differs = true;
        const int32_t character = i < kMembers ? g_local.chars[i] : 0;
        const bool mineStock = IsStock(character, mine), theirsStock = IsStock(character, theirs);
        localStock = localStock && mineStock;
        peerStock = peerStock && theirsStock;
        if (i == kMembers) {
            HookLog("CharData: the gameplay files all characters share (0000_00.arc) differ: this "
                    "player's are %016llX (%s), the opponent's %016llX (%s)\n",
                    static_cast<unsigned long long>(mine), mineStock ? "stock" : "modified",
                    static_cast<unsigned long long>(theirs), theirsStock ? "stock" : "modified");
            continue;
        }
        HookLog("CharData: character %d (P%d's member %d) differs: this player's gameplay files "
                "(in %04d_param.arc, %04d_cmn.arc and its colour's archive) are %016llX (%s), the "
                "opponent's %016llX (%s)\n",
                character, i / 3 + 1, i % 3 + 1, character, character,
                static_cast<unsigned long long>(mine),
                mineStock ? "stock" : "modified", static_cast<unsigned long long>(theirs),
                theirsStock ? "stock" : "modified");
    }
    if (!differs) {
        // Also after a comparison that said otherwise, should one ever have.
        g_warning.store(kNone, std::memory_order_relaxed);
        g_differs.store(false, std::memory_order_relaxed);
        return;
    }
    const int warning = localStock && !peerStock ? kOpponentHasMod
                      : !localStock && peerStock ? kOpponentLacksMod : kBothDiffer;
    HookLog("CharData: the two players' character files differ (%s); a desync of this game is "
            "expected and its replay is not sent\n",
            warning == kOpponentHasMod ? "the opponent's are modified"
            : warning == kOpponentLacksMod ? "this player's are modified" : "both are modified");
    g_shownSince.store(0, std::memory_order_relaxed);
    g_warning.store(warning, std::memory_order_relaxed);
    g_differs.store(true, std::memory_order_relaxed);
}
} // namespace

void CharData_OnBoot(const int32_t p1[3], const int32_t p2[3], const int32_t p1Colors[3],
                     const int32_t p2Colors[3])
{
    g_localValid = g_sent = g_compared = false;
    g_warning.store(kNone, std::memory_order_relaxed);
    g_differs.store(false, std::memory_order_relaxed);
    if (!Netplay_IsActive() || Netplay_IsSpectator()) return;
    g_local = {};
    g_local.type = PACKET_EXTENSION;
    g_local.magic = kMagic;
    for (int i = 0; i < kMembers; ++i) {
        g_local.chars[i] = i < 3 ? p1[i] : p2[i - 3];
        g_local.colors[i] = i < 3 ? p1Colors[i] : p2Colors[i - 3];
        g_local.hashes[i] = HashCharacter(g_local.chars[i], g_local.colors[i]);
    }
    g_local.hashes[kMembers] = HashCharacter(0, 0);
    g_localValid = true;
    CharData_Update();
    Compare();
}

bool CharData_HandleExtension(const void* data, size_t size)
{
    if (!data || size != sizeof(Packet)) return false;
    Packet packet;
    memcpy(&packet, data, sizeof(packet));
    if (packet.magic != kMagic) return false;
    g_peer = packet;
    g_peerValid = true;
    // Theirs for the game this side is in, or kept for the boot that follows.
    if (g_localValid && SameRoster()) g_compared = false;
    Compare();
    return true;
}

void CharData_Update()
{
    if (g_localValid && !g_sent)
        g_sent = Netplay_SendExtensionPacket(&g_local, sizeof(g_local), true);
}

bool CharData_Differs()
{
    return g_differs.load(std::memory_order_relaxed);
}

void CharData_Draw()
{
    const int warning = g_warning.load(std::memory_order_relaxed);
    if (warning == kNone || !Netplay_IsActive() || !FrameStepper_IsBattleSynchronized()) return;
    // Five seconds from the first frame of the game that is drawn.
    const ULONGLONG now = GetTickCount64();
    ULONGLONG since = g_shownSince.load(std::memory_order_relaxed);
    if (!since) {
        since = now;
        g_shownSince.store(since, std::memory_order_relaxed);
    }
    if (now - since >= kWarningMs) {
        g_warning.store(kNone, std::memory_order_relaxed);
        return;
    }
    const char* first = warning == kOpponentHasMod
        ? "Your opponent is using a mod that edits character stats and you don't have it."
        : warning == kOpponentLacksMod
            ? "Your opponent doesn't have the mod that edits character stats."
            : "You and your opponent have different mods that edit character stats.";
    const char* second = "The game is probably going to desync.";

    const ImGuiIO& io = ImGui::GetIO();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float unit = io.DisplaySize.y / 720.0f; // sizes are for a 720-line picture
    float size = 30.0f * unit;
    ImVec2 firstSize = font->CalcTextSizeA(size, FLT_MAX, 0.0f, first);
    // Whatever the font, the longer line fits the picture.
    const float most = io.DisplaySize.x - 60.0f * unit;
    if (firstSize.x > most) {
        size *= most / firstSize.x;
        firstSize = font->CalcTextSizeA(size, FLT_MAX, 0.0f, first);
    }
    const ImVec2 secondSize = font->CalcTextSizeA(size, FLT_MAX, 0.0f, second);
    const float pad = 12.0f * unit, gap = 4.0f * unit, top = 24.0f * unit;
    const float width = (firstSize.x > secondSize.x ? firstSize.x : secondSize.x) + 2.0f * pad;
    const float centre = io.DisplaySize.x * 0.5f;
    draw->AddRectFilled(ImVec2(centre - width * 0.5f, top),
                        ImVec2(centre + width * 0.5f, top + 2.0f * pad + 2.0f * size + gap),
                        IM_COL32(0, 0, 0, 170), 6.0f * unit);
    const ImU32 white = IM_COL32(255, 255, 255, 255), yellow = IM_COL32(255, 220, 90, 255);
    draw->AddText(font, size, ImVec2(centre - firstSize.x * 0.5f, top + pad), white, first);
    draw->AddText(font, size, ImVec2(centre - secondSize.x * 0.5f, top + pad + size + gap), yellow,
                  second);
}
