// Native checks of the installer's portable half (tools/install_ui.h), and
// pictures of its screens.
//
//   c++ -std=c++20 -O2 -IUMVC3Hook/code tools/test_install.cpp
//       UMVC3Hook/code/space_bg.cpp -o build/test_install   (one command)
//   build/test_install [output-dir [archive]]
//
// With an output directory it writes each screen as a .ppm, drawn at the
// installer's default size with the real backdrop. The installer's text is
// drawn by Windows, so here every run of text is a box of about its size.

#include "install_ui.h"

#include <cstdio>
#include <cstdlib>

using namespace install;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what)
{
    if (ok) return;
    ++g_failures;
    fprintf(stderr, "FAIL: %s\n", what);
}

void TestVdf()
{
    const std::string library =
        "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\"\n"
        "\t\t\"label\"\t\t\"\"\n\t\t\"apps\"\n\t\t{\n\t\t\t\"357190\"\t\t\"123\"\n\t\t}\n\t}\n"
        "\t\"1\"\n\t{\n\t\t\"PATH\"\t\t\"/media/games/SteamLibrary\"\n\t}\n}\n";
    const std::vector<std::string> paths = VdfValues(library, "path");
    Check(paths.size() == 2, "two library paths");
    Check(paths.size() == 2 && paths[0] == "C:\\Program Files (x86)\\Steam", "escaped Windows path");
    Check(paths.size() == 2 && paths[1] == "/media/games/SteamLibrary", "key matched without case");
    // A key that opens a block has no value; a value that equals the key is not a key.
    Check(VdfValues(library, "apps").empty(), "block key has no value");
    Check(VdfValues("\"a\" \"path\" \"path\" \"x\"", "path").size() == 1, "value equal to the key");

    const std::string manifest =
        "\"AppState\"\n{\n\t\"appid\"\t\t\"357190\"\n\t\"name\"\t\t\"ULTIMATE MARVEL VS. CAPCOM 3\"\n"
        "\t\"StateFlags\"\t\t\"4\"\n\t\"installdir\"\t\t\"ULTIMATE MARVEL VS. CAPCOM 3\"\n}\n";
    const std::vector<std::string> dir = VdfValues(manifest, "installdir");
    Check(dir.size() == 1 && dir[0] == "ULTIMATE MARVEL VS. CAPCOM 3", "installdir");
}

void TestOverride()
{
    const std::string head = "WINE REGISTRY Version 2\n;; All keys relative to \\\\User\\\\S-1-5-21\n\n"
                             "#arch=win64\n\n[Software\\\\Wine\\\\DllOverrides] 1700000000\n"
                             "#time=1da0000000\n\"d3d9\"=\"native\"\n";
    const std::string wanted =
        "\n[Software\\\\Wine\\\\AppDefaults\\\\umvc3.exe\\\\DllOverrides] 1800000000\n"
        "\"dinput8\"=\"native,builtin\"\n";

    std::string fresh = head;
    Check(AddWineDllOverride(fresh, "umvc3.exe", "dinput8", 1800000000) == OverrideResult::Added,
          "override added to a prefix without the key");
    Check(fresh == head + wanted, "new key appended whole");
    Check(AddWineDllOverride(fresh, "umvc3.exe", "dinput8", 1) == OverrideResult::Present,
          "second run changes nothing");
    Check(fresh == head + wanted, "second run left the file alone");

    // The key exists (in another case) with other values, and more keys follow.
    const std::string existing = head +
        "\n[software\\\\wine\\\\appdefaults\\\\UMVC3.exe\\\\dlloverrides] 1700000001\n"
        "#time=1da0000001\n\"xinput1_3\"=\"builtin\"\n"
        "\n[Software\\\\Zeta] 1700000002\n\"dinput8\"=\"elsewhere\"\n";
    std::string merged = existing;
    Check(AddWineDllOverride(merged, "umvc3.exe", "dinput8", 5) == OverrideResult::Added,
          "override added to an existing key");
    Check(merged.find("#time=1da0000001\n\"dinput8\"=\"native,builtin\"\n\"xinput1_3\"") !=
              std::string::npos,
          "value placed under the key's time line");
    Check(merged.size() == existing.size() + strlen("\"dinput8\"=\"native,builtin\"\n"),
          "nothing else changed");

    std::string chosen = head +
        "\n[Software\\\\Wine\\\\AppDefaults\\\\umvc3.exe\\\\DllOverrides] 1700000001\n"
        "\"DINPUT8\"=\"builtin\"\n";
    const std::string chosenBefore = chosen;
    Check(AddWineDllOverride(chosen, "umvc3.exe", "dinput8", 5) == OverrideResult::Present &&
              chosen == chosenBefore,
          "a value the user set is kept");

    std::string other = "REGEDIT4\n";
    Check(AddWineDllOverride(other, "umvc3.exe", "dinput8", 5) == OverrideResult::NotRegistry,
          "unknown file refused");
}

void Put16(std::vector<unsigned char>& out, unsigned v)
{
    out.push_back(v & 255);
    out.push_back((v >> 8) & 255);
}
void Put32(std::vector<unsigned char>& out, unsigned v)
{
    Put16(out, v & 0xffff);
    Put16(out, v >> 16);
}

// One file of a test archive: its contents, and how they are packed.
struct Packed {
    std::string name;
    std::string data;
    unsigned method = 0;
    std::vector<unsigned char> packed = {}; // empty: the data as it is
    bool descriptor = false; // sizes after the data, as a streaming packer writes them
};

std::vector<unsigned char> MakeZip(const std::vector<Packed>& files)
{
    std::vector<unsigned char> zip, central;
    for (const Packed& file : files) {
        const std::vector<unsigned char> packed =
            file.packed.empty() ? std::vector<unsigned char>(file.data.begin(), file.data.end())
                                : file.packed;
        const unsigned crc =
            zip::Crc32(reinterpret_cast<const unsigned char*>(file.data.data()), file.data.size());
        const unsigned size = static_cast<unsigned>(file.data.size());
        const unsigned packedSize = static_cast<unsigned>(packed.size());
        const unsigned flags = file.descriptor ? 8 : 0;
        const unsigned local = static_cast<unsigned>(zip.size());
        Put32(zip, 0x04034b50);
        Put16(zip, 20); Put16(zip, flags); Put16(zip, file.method); Put32(zip, 0);
        Put32(zip, file.descriptor ? 0 : crc);
        Put32(zip, file.descriptor ? 0 : packedSize); Put32(zip, file.descriptor ? 0 : size);
        Put16(zip, static_cast<unsigned>(file.name.size())); Put16(zip, 0);
        zip.insert(zip.end(), file.name.begin(), file.name.end());
        zip.insert(zip.end(), packed.begin(), packed.end());
        if (file.descriptor) {
            Put32(zip, 0x08074b50); Put32(zip, crc); Put32(zip, packedSize); Put32(zip, size);
        }
        Put32(central, 0x02014b50);
        Put16(central, 30); Put16(central, 20); Put16(central, flags); Put16(central, file.method);
        Put32(central, 0); Put32(central, crc);
        Put32(central, packedSize); Put32(central, size);
        Put16(central, static_cast<unsigned>(file.name.size())); Put16(central, 0); Put16(central, 0);
        Put16(central, 0); Put16(central, 0); Put32(central, 0); Put32(central, local);
        central.insert(central.end(), file.name.begin(), file.name.end());
    }
    const unsigned centralAt = static_cast<unsigned>(zip.size());
    zip.insert(zip.end(), central.begin(), central.end());
    Put32(zip, 0x06054b50);
    Put16(zip, 0); Put16(zip, 0);
    Put16(zip, static_cast<unsigned>(files.size())); Put16(zip, static_cast<unsigned>(files.size()));
    Put32(zip, static_cast<unsigned>(central.size())); Put32(zip, centralAt); Put16(zip, 0);
    return zip;
}

bool Unpacks(const std::vector<unsigned char>& zip, const ZipFile& file, const std::string& expected)
{
    std::vector<unsigned char> data;
    return zip::Read(zip, file, data) && data.size() == expected.size() &&
           memcmp(data.data(), expected.data(), expected.size()) == 0;
}

// Deflate streams from zlib, one of each kind of block.
// A fixed-code block that is nearly all one long copy overlapping itself.
std::string FixedText()
{
    std::string text;
    for (int i = 0; i < 600; ++i) text += static_cast<char>('a' + i * i % 7);
    return text;
}
const std::vector<unsigned char> kFixedStream = {0x4b, 0x4c, 0x4a, 0x4d, 0x4e, 0x4e, 0x4d, 0x4a,
                                                 0x1c, 0xa5, 0x46, 0x29, 0x6a, 0x52, 0x00};

// A block with its own codes: 300 letters with uneven odds and a repeat.
std::string DynamicText()
{
    static const int kLetter[8] = {0, 0, 0, 0, 1, 1, 2, 3};
    std::string text;
    unsigned x = 1;
    for (int i = 0; i < 200; ++i) {
        x = (x * 1103515245u + 12345u) & 0x7fffffffu;
        text += static_cast<char>('a' + kLetter[(x >> 16) & 7]);
    }
    return text + text.substr(50, 100);
}
const std::vector<unsigned char> kDynamicStream = {
    0xb5, 0x4e, 0x87, 0x0d, 0xc0, 0x30, 0x0c, 0xba, 0xd5, 0xc0, 0xff, 0x37, 0x94, 0xd1,
    0x9e, 0xd0, 0x58, 0x0a, 0x11, 0x60, 0x08, 0x79, 0x3d, 0x20, 0x04, 0x9c, 0x3c, 0xe4,
    0x49, 0xa2, 0xc2, 0xde, 0x71, 0x00, 0xc0, 0x1c, 0xe6, 0x35, 0x1b, 0x39, 0x2e, 0x46,
    0xca, 0x0a, 0x68, 0x15, 0x54, 0xf3, 0x14, 0xd3, 0xe6, 0x8b, 0x97, 0xdf, 0xeb, 0x6a,
    0x0a, 0x02, 0x74, 0x80, 0xa5, 0x46, 0xb8, 0xbe, 0xac, 0xba, 0xad, 0xb7, 0x33, 0xb7,
    0xbb, 0x38, 0x5b, 0x93, 0x34, 0xd4, 0xdb, 0x62, 0x58, 0xcd, 0xff, 0xbf, 0x7a, 0x00};

// "LOADER" in a block that is not compressed.
const std::vector<unsigned char> kStoredStream = {0x01, 0x06, 0x00, 0xf9, 0xff, 0x4c,
                                                  0x4f, 0x41, 0x44, 0x45, 0x52};

void TestZip(const char* realArchive)
{
    std::vector<ZipFile> files;
    const std::vector<unsigned char> zip =
        MakeZip({{"dinput8.dll", "LOADER"}, {"Timestone.asi", "PLUGIN-BYTES"}});
    Check(ListZip(zip, files) && files.size() == 2, "two stored files listed");
    Check(files.size() == 2 && files[1].name == "Timestone.asi" && files[1].size == 12 &&
              Unpacks(zip, files[1], "PLUGIN-BYTES"),
          "stored file read");
    Check(ListZip(MakeZip({{"dinput8.dll", "L"}, {"Timestone.asi", "P"},
                  {"TimestoneInstall.exe", "I"}, {"Timestone-THIRDPARTYNOTICES", "N"}}), files),
          "full package listed");
    DropPackageOnlyFiles(files);
    Check(files.size() == 2 && files[0].name == "dinput8.dll" && files[1].name == "Timestone.asi",
          "installer and notices stay out of the game folder");
    Check(!ListZip(MakeZip({{"../evil.dll", "x"}}), files), "path outside the folder refused");
    Check(!ListZip(MakeZip({{"sub/a.dll", "x"}}), files), "subfolder refused");
    Check(!ListZip(MakeZip({{"a.dll", "x"}, {"a.dll", "y"}}), files), "duplicate refused");
    Check(!ListZip(MakeZip({{"a.dll", "x", 12}}), files), "unknown packing refused");
    std::vector<unsigned char> cut = zip;
    cut.resize(cut.size() - 30);
    Check(!ListZip(cut, files), "truncated archive refused");

    // Compressed files, one of each kind of deflate block.
    const std::vector<unsigned char> packed =
        MakeZip({{"dinput8.dll", "LOADER", 8, kStoredStream},
                 {"Timestone.asi", FixedText(), 8, kFixedStream},
                 {"notes.txt", DynamicText(), 8, kDynamicStream, true},
                 {"empty.txt", "", 8, {0x03, 0x00}}});
    std::vector<std::vector<unsigned char>> contents;
    Check(ListZip(packed, files) && files.size() == 4, "compressed files listed");
    Check(files.size() == 4 && Unpacks(packed, files[0], "LOADER"), "uncompressed block read");
    Check(files.size() == 4 && Unpacks(packed, files[1], FixedText()), "fixed-code block read");
    Check(files.size() == 4 && Unpacks(packed, files[2], DynamicText()),
          "own-code block read, sizes after the data");
    Check(files.size() == 4 && ReadZipFiles(packed, files, contents) && contents[3].empty(),
          "every file read, the empty one too");

    // A compressed file that does not unpack to what the archive records.
    std::vector<unsigned char> stream = kDynamicStream;
    stream.resize(stream.size() - 20);
    const std::vector<unsigned char> shortZip = MakeZip({{"a.txt", DynamicText(), 8, stream}});
    Check(ListZip(shortZip, files) && !ReadZipFiles(shortZip, files, contents),
          "cut-off stream refused");
    const std::vector<unsigned char> longZip =
        MakeZip({{"a.txt", DynamicText() + "x", 8, kDynamicStream}});
    Check(ListZip(longZip, files) && !ReadZipFiles(longZip, files, contents),
          "stream shorter than the recorded size refused");
    const std::vector<unsigned char> wrongZip =
        MakeZip({{"a.txt", std::string(DynamicText().size(), 'a'), 8, kDynamicStream}});
    Check(ListZip(wrongZip, files) && !ReadZipFiles(wrongZip, files, contents),
          "wrong CRC-32 refused");
    Check(!ListZip(MakeZip({{"a.txt", std::string(5000, 'a'), 8, {0x03, 0x00}}}), files),
          "impossible unpacked size refused");
    // Every damaged copy of the stream is refused, and none reads or writes
    // outside its buffers (run under a sanitizer to see that).
    const std::string text = DynamicText();
    std::vector<unsigned char> out(text.size());
    unsigned accepted = 0;
    for (size_t at = 0; at < kDynamicStream.size(); ++at)
        for (int bit = 0; bit < 8; ++bit) {
            stream = kDynamicStream;
            stream[at] ^= static_cast<unsigned char>(1 << bit);
            if (zip::Inflate(stream.data(), stream.size(), out.data(), out.size()) &&
                memcmp(out.data(), text.data(), text.size()) != 0 &&
                zip::Crc32(out.data(), out.size()) ==
                    zip::Crc32(reinterpret_cast<const unsigned char*>(text.data()), text.size()))
                ++accepted;
        }
    Check(accepted == 0, "damaged streams refused");

    if (FILE* file = fopen(realArchive, "rb")) {
        std::vector<unsigned char> real;
        unsigned char buffer[65536];
        for (size_t got; (got = fread(buffer, 1, sizeof(buffer), file)) > 0;)
            real.insert(real.end(), buffer, buffer + got);
        fclose(file);
        bool asi = false, loader = false, installer = false;
        const bool listed = ListZip(real, files) && ReadZipFiles(real, files, contents);
        for (size_t i = 0; listed && i < files.size(); ++i) {
            const bool program = contents[i].size() > 2 && contents[i][0] == 'M';
            asi |= files[i].name == "Timestone.asi" && program;
            loader |= files[i].name == "dinput8.dll" && program;
            installer |= files[i].name == "TimestoneInstall.exe" && program;
        }
        Check(listed && asi && loader && installer, "the built Timestone.zip unpacks its three binaries");
        printf("%s: %zu files\n", realArchive, files.size());
    } else {
        printf("%s not found; skipped\n", realArchive);
    }
}

void TestRelease(const char* builtPlugin)
{
    const std::string json =
        "{\"tag_name\":\"v0.6.7\",\"assets\":[{\"name\":\"Timestone.zip\",\"uploader\":{\"login\":\"x\"},"
        "\"size\":7884374,\"digest\":\"sha256:ec2b684db1845063d3e92280fc43126b75047471c165184870be6808e4aa69ef\","
        "\"browser_download_url\":\"https://github.com/tilderain/Timestone/releases/download/v0.6.7/Timestone.zip\"},"
        "{\"name\":\"TimestoneInstall.sh\",\"size\": 12,\"digest\":\"sha256:"
        "0000000000000000000000000000000000000000000000000000000000000000\","
        "\"browser_download_url\":\"https://example.invalid/sh\"}]}";
    std::string tag, url, sha;
    unsigned long long size = 1;
    Check(ExtractJsonString(json, "tag_name", 0, tag) && tag == "v0.6.7", "release tag");
    Check(ParseReleaseAsset(json, "Timestone.zip", url, sha, &size) && size == 7884374 &&
              sha.size() == 64 && sha[0] == 'e' && url.rfind("/Timestone.zip") != std::string::npos,
          "zip asset: url, digest and size");
    Check(ParseReleaseAsset(json, "TimestoneInstall.sh", url, sha, &size) && size == 12 &&
              url == "https://example.invalid/sh",
          "second asset is not confused with the first");
    Check(!ParseReleaseAsset(json, "Missing.zip", url, sha), "missing asset");

    Check(IsNewerVersion("v0.6.7", "0.6.6") && !IsNewerVersion("v0.6.6", "0.6.6") &&
              !IsNewerVersion("0.6.6", "0.7.0") && IsNewerVersion("0.10.0", "0.9.9") &&
              IsNewerVersion(L"v1.0", L"0.9.9") && IsNewerVersion("nightly", "0.6.6") &&
              !IsNewerVersion("nightly", "nightly"),
          "version order");

    Check(Sha256Hex(reinterpret_cast<const unsigned char*>("abc"), 3) ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256 of abc");
    Check(Sha256Hex(nullptr, 0) ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256 of nothing");
    const std::string longText(1000, 'a'); // crosses blocks, and a 56..63 byte tail (1000 % 64 = 40) is below
    Check(Sha256Hex(reinterpret_cast<const unsigned char*>(longText.data()), 1000) ==
              "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3",
          "SHA-256 of a thousand a");
    Check(Sha256Hex(reinterpret_cast<const unsigned char*>(longText.data()), 60) ==
              "11ee391211c6256460b6ed375957fadd8061cafbb31daf967db875aebd5aaad4",
          "SHA-256 with the length in a second block");

    if (FILE* file = fopen(builtPlugin, "rb")) {
        std::vector<unsigned char> bytes;
        unsigned char buffer[65536];
        for (size_t got; (got = fread(buffer, 1, sizeof(buffer), file)) > 0;)
            bytes.insert(bytes.end(), buffer, buffer + got);
        fclose(file);
        const std::string version = PeProductVersion(bytes);
        printf("%s: version %s\n", builtPlugin, version.c_str());
        Check(!version.empty() && version[0] >= '0' && version[0] <= '9', "plugin version read from its file");
    }
}

// Text as boxes: about the width a proportional font gives, wrapped the way
// the real painter wraps.
class BoxText final : public TextPainter {
public:
    explicit BoxText(SoftCanvas& canvas) : canvas_(canvas) {}

    float BlockHeight(FontId font, const wchar_t* text, float width, unsigned) override
    {
        return Lines(font, text, width) * LineHeight(font);
    }

    void Draw(FontId font, const wchar_t* text, Rect rect, Color color, unsigned flags) override
    {
        if (!text[0]) return;
        const float line = LineHeight(font), ink = kFontHeight[static_cast<int>(font)] * 0.62f;
        const bool single = flags & (kTextMiddle | kTextRight);
        const int lines = single ? 1 : Lines(font, text, rect.w);
        float width = Width(font, text);
        if (width > rect.w) width = rect.w;
        for (int i = 0; i < lines; ++i) {
            const float lineW = lines > 1 && i + 1 < lines ? rect.w * 0.94f
                                : lines > 1 ? rect.w * 0.5f : width;
            const float y = single ? rect.y + (rect.h - ink) * 0.5f : rect.y + i * line + (line - ink) * 0.5f;
            const float x = flags & kTextRight ? rect.x + rect.w - lineW : rect.x + (rect.w - lineW) * 0.5f;
            canvas_.Fill(x, y, lineW, ink, lobby::WithAlpha(color, 0.55f));
        }
    }

private:
    static float LineHeight(FontId font) { return kFontHeight[static_cast<int>(font)] * 1.3f; }
    static float Width(FontId font, const wchar_t* text)
    {
        return wcslen(text) * kFontHeight[static_cast<int>(font)] * 0.5f;
    }
    static int Lines(FontId font, const wchar_t* text, float width)
    {
        int lines = 0;
        const wchar_t* start = text;
        for (const wchar_t* c = text;; ++c) {
            if (*c && *c != L'\n') continue;
            const float w = (c - start) * kFontHeight[static_cast<int>(font)] * 0.5f;
            lines += w > width ? static_cast<int>(w / width) + 1 : 1;
            if (!*c) break;
            start = c + 1;
        }
        return lines;
    }

    SoftCanvas& canvas_;
};

void RenderScreens(const char* directory)
{
    std::vector<unsigned char> tile(lobby::kSpaceStarsTileBytes);
    std::vector<uint8_t> stars(lobby::kSpaceStarsRgbaBytes);
    FILE* file = fopen("UMVC3Hook/assets/space_stars_512.dxt1", "rb");
    const bool haveStars = file && fread(tile.data(), 1, tile.size(), file) == tile.size() &&
                           lobby::BuildSpaceStarsRgba(tile.data(), tile.size(), stars.data());
    if (file) fclose(file);
    Check(haveStars, "star tile read (run from the repository root)");

    struct Shot {
        const char* name;
        View view;
        uint32_t frame;
    };
    std::vector<Shot> shots;
    {
        View v;
        v.title = L"TIMESTONE";
        v.message = L"Looking for Ultimate Marvel vs. Capcom 3...";
        v.busy = true;
        shots.push_back({"searching", v, 40});
    }
    {
        View v;
        v.title = L"INSTALL TIMESTONE";
        v.message = L"Timestone v0.6.6 will be installed into:";
        v.detail = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\ULTIMATE MARVEL VS. CAPCOM 3";
        v.buttons[0] = L"INSTALL"; v.buttons[1] = L"BROWSE"; v.buttons[2] = L"CLOSE";
        v.buttonCount = 3;
        shots.push_back({"ready", v, 1500});
    }
    {
        View v;
        v.title = L"TIMESTONE INSTALL";
        v.message = L"Downloading Timestone v0.6.6";
        v.progress = true;
        v.fraction = 0.62f;
        v.status = L"4.9 MB of 7.9 MB";
        shots.push_back({"progress", v, 3200});
    }
    {
        View v;
        v.title = L"INSTALL FAILED";
        v.message = L"The new files could not be put into the game folder.\n"
                    L"Close the game and anything else using the folder, then try again.\n\n"
                    L"Windows error 5 on dinput8.dll";
        v.buttons[0] = L"RETRY"; v.buttons[1] = L"CLOSE";
        v.buttonCount = 2;
        v.cursor = 1;
        shots.push_back({"failed", v, 4700});
    }

    const int width = 960, height = 540;
    std::vector<uint32_t> pixels(static_cast<size_t>(width) * height);
    for (Shot& shot : shots) {
        shot.view.footer = L"Timestone Install 0.6.6";
        SoftCanvas canvas(pixels.data(), width, height, haveStars ? stars.data() : nullptr);
        BoxText text(canvas);
        const Layout layout = DrawScreen(canvas, text, shot.view, shot.frame);
        Check(layout.panel.y > 0.0f && layout.panel.y + layout.panel.h < kScreenH, "panel fits the window");
        for (int i = 0; i < shot.view.buttonCount; ++i)
            Check(layout.buttons[i].x >= layout.panel.x + 20.0f &&
                      layout.buttons[i].x + layout.buttons[i].w <= layout.panel.x + layout.panel.w - 20.0f,
                  "buttons inside the panel");
        const std::string path = std::string(directory) + "/install_" + shot.name + ".ppm";
        FILE* out = fopen(path.c_str(), "wb");
        if (!out) {
            Check(false, "picture written");
            continue;
        }
        fprintf(out, "P6\n%d %d\n255\n", width, height);
        for (const uint32_t pixel : pixels) {
            const unsigned char rgb[3] = {static_cast<unsigned char>(pixel >> 16),
                                          static_cast<unsigned char>(pixel >> 8),
                                          static_cast<unsigned char>(pixel)};
            fwrite(rgb, 1, 3, out);
        }
        fclose(out);
        printf("wrote %s\n", path.c_str());
    }
}

} // namespace

int main(int argc, char** argv)
{
    TestVdf();
    TestOverride();
    TestZip(argc > 2 ? argv[2] : "Timestone.zip");
    TestRelease("Timestone.asi");
    if (argc > 1) RenderScreens(argv[1]);
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("install checks passed\n");
    return 0;
}
