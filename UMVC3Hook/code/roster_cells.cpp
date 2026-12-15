// The character select book's two spare cells. Reverse engineering and the
// reasons for each step: doc/native_character_select.md.
#include "../pch.h"
#include "roster_cells.h"

#include "lobby_avatar.h"
#include "mk10utils.h"
#include "zip_reader.h"
#include "../kiero/minhook/include/MinHook.h"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern void HookLog(const char* fmt, ...);

namespace rostercells {
namespace {

// ---------------------------------------------------------------------------
// Native addresses and layouts
// ---------------------------------------------------------------------------
// rModel__convert (model, stream): reads a MOD file into the resource. The
// vertex data is read straight into the locked vertex buffer, in one
// MtDataReader__read (reader, destination, bytes) whose size is the header's.
constexpr uintptr_t RMODEL_CONVERT = 0x1405A2B70;
constexpr uintptr_t DATAREADER_READ = 0x1404C4780;
constexpr size_t RMODEL_PATH = 0x0C;            // cResource::mPath, char[64]
constexpr size_t RMODEL_MESHES = 0x90;          // 0x38 bytes each
constexpr size_t RMODEL_MESH_COUNT = 0x98;
constexpr size_t RMODEL_NAME_COUNT = 0xAC;
constexpr size_t RMODEL_VERTEX_BYTES = 0xC8;
constexpr size_t RMODEL_BOUNDS_MIN = 0x100;     // float[3]: positions are 16 bit, scaled by these
constexpr size_t RMODEL_BOUNDS_MAX = 0x110;
constexpr size_t RMODEL_MATERIAL_NAMES = 0x270; // char[0x80] each
constexpr size_t kMeshSize = 0x38;
constexpr size_t MESH_VERTEX_COUNT = 0x02;      // uint16_t
constexpr size_t MESH_ID = 0x04;                // material index in bits 12..23
constexpr size_t MESH_STRIDE = 0x0A;            // uint8_t
constexpr size_t MESH_FIRST_VERTEX = 0x0C;
constexpr size_t MESH_VERTEX_OFFSET = 0x10;
// The book's vertices: position (int16 x 3), skinning, then the texture
// coordinates as two half floats.
constexpr size_t kVertexSize = 40;
constexpr size_t VERTEX_UV = 24;

// uScheduler__findUiModelBaseUnit (scheduler, name) -> the model unit;
// cChrTrace__findByJointId (model unit, id) -> its material for a cell;
// material vtable +0x50 (material, nDraw texture): what the background does
// with each face it loads (uMenuChrSelBgMain__initializeRosterTextures).
constexpr uintptr_t SCHEDULER_FIND_MODEL = 0x1402DE580;
constexpr uintptr_t MODEL_FIND_MATERIAL = 0x140326B90;
constexpr size_t MATERIAL_VT_SET_TEXTURE = 0x50;
// nDraw__Material__searchState (material, 3, hash) -> the texture state of
// that name, the nDraw texture at +8. 0xCD06F36B is the base map, which is
// what vtable +0x50 sets (nDraw__Material__setBaseMap).
constexpr uintptr_t MATERIAL_SEARCH_STATE = 0x1405DDA80;
constexpr uint32_t kBaseMapState = 0xCD06F36B;
constexpr size_t MATERIAL_VT_SET_COLOR = 0x40; // (material, float[4])
// uMenuChrSelBgMain__setSelectionMaterialColor (background, model, cell,
// color*): how the background lights and darkens one cell's piece in one of
// its twelve highlight models, every frame for the cells it looks at. Model 6
// is chs_meku_seld2_a.
constexpr uintptr_t BGMAIN_SET_CELL_COLOR = 0x14036E840;
constexpr uint32_t kTagModelP2 = 6;
constexpr size_t BGMAIN_SCHEDULER = 0x58;
// nDraw::Texture, as the lobby's profile pictures are made (lobby_native.cpp).
constexpr uintptr_t NDRAW_TEXTURE_ALLOC = 0x140781C40; // (size, align) -> memory
constexpr uintptr_t NDRAW_TEXTURE_CTOR = 0x140781720;  // (this, w, h, mips, 1, format, 0, 0, 0, 0, pixels)
constexpr size_t NDRAW_TEXTURE_SIZE = 0x78;
constexpr uint32_t kTexFormatFace = 0x2A; // DXT5 holding Y in alpha, Cr / alpha / Cb in the color
constexpr uintptr_t COMPOSE_LOCALIZED_NAME = 0x1404552A0; // (mode, path, out, 1)
constexpr uint32_t kArcTextureType = 0x241F5DEB;

// A tile's texture is laid out as the roster's own faces are: 128 x 128, the
// tile in the rows from 31 down.
constexpr int kFaceSize = 128;
// The tiles are carried by player 2's tag model, at its own depth. (The
// layers are 1 apart: faces 0, player 1's tags 2, player 2's tags 3, cursor
// frames 4 and 5.) Seen in runs: over the two cells, what is at that depth or
// nearer is drawn (player 2's tag, the cursor frames) and everything put
// lower was not (the face model's plate at 0, pieces lowered to about 1.3),
// so the pieces are left where they are. Player 1's tags are then under them.

template <typename T> T& Field(void* object, size_t offset)
{
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(object) + offset);
}

template <typename Fn> Fn Native(uintptr_t address)
{
    return reinterpret_cast<Fn>(_addr(address));
}

// ---------------------------------------------------------------------------
// Half floats
// ---------------------------------------------------------------------------
float HalfToFloat(uint16_t half)
{
    const int exponent = (half >> 10) & 31;
    const float mantissa = static_cast<float>(half & 1023) / 1024.0f;
    const float value = exponent == 0 ? std::ldexp(mantissa, -14)
                                      : std::ldexp(1.0f + mantissa, exponent - 15);
    return (half & 0x8000) ? -value : value;
}

uint16_t FloatToHalf(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000);
    int exponent = static_cast<int>((bits >> 23) & 0xFF) - 127 + 15;
    uint32_t mantissa = (bits & 0x7FFFFF) + 0x1000; // round to nearest
    if (mantissa & 0x800000) {
        mantissa = 0;
        ++exponent;
    }
    if (exponent <= 0) return sign; // too small for a texture coordinate to matter
    if (exponent >= 31) return static_cast<uint16_t>(sign | 0x7C00);
    return static_cast<uint16_t>(sign | (exponent << 10) | (mantissa >> 13));
}

// ---------------------------------------------------------------------------
// The models
// ---------------------------------------------------------------------------
struct Piece {
    uint8_t* vertices = nullptr;
    int count = 0;
};

struct Point {
    uint8_t* vertex;
    float x, y, v;
    float z = 0.0f, u = 0.0f;
};

struct Model {
    float min[3], max[3];
    Point Read(uint8_t* vertex) const
    {
        int16_t position[3];
        uint16_t uv[2];
        std::memcpy(position, vertex, sizeof(position));
        std::memcpy(uv, vertex + VERTEX_UV, sizeof(uv));
        const auto axis = [&](int i) {
            return min[i] + static_cast<float>(position[i]) / 32767.0f * (max[i] - min[i]);
        };
        return {vertex, axis(0), axis(1), HalfToFloat(uv[1]), axis(2), HalfToFloat(uv[0])};
    }
    void WritePosition(uint8_t* vertex, float x, float y, float z) const
    {
        const float at[3] = {x, y, z};
        int16_t position[3];
        for (int i = 0; i < 3; ++i) {
            const float scaled = (at[i] - min[i]) / (max[i] - min[i]) * 32767.0f;
            position[i] = static_cast<int16_t>(scaled < 0.0f ? 0.0f : scaled > 32767.0f ? 32767.0f
                                                                                        : scaled + 0.5f);
        }
        std::memcpy(vertex, position, sizeof(position));
    }
};

void WriteUv(uint8_t* vertex, float u, float v)
{
    const uint16_t uv[2] = {FloatToHalf(u), FloatToHalf(v)};
    std::memcpy(vertex + VERTEX_UV, uv, sizeof(uv));
}

// The distinct values of a coordinate, ascending.
std::vector<float> Levels(const std::vector<Point>& points, float Point::*axis)
{
    std::vector<float> values;
    for (const Point& point : points) values.push_back(point.*axis);
    std::sort(values.begin(), values.end());
    std::vector<float> levels;
    for (const float value : values)
        if (levels.empty() || value - levels.back() > 1.0f) levels.push_back(value);
    return levels;
}

int LevelOf(const std::vector<float>& levels, float value)
{
    int best = 0;
    for (int i = 1; i < static_cast<int>(levels.size()); ++i)
        if (std::fabs(levels[i] - value) < std::fabs(levels[best] - value)) best = i;
    return best;
}

// The plate over the two cells: eleven columns of vertices by four rows, the
// sixth column the line between the cells. Part of piece 0 (RANDOM ONE) in
// the face model and in the two cursor-frame models.
struct Plate {
    std::vector<float> columns, rows;
    uint8_t* vertex[11][4] = {};
};

bool FindPlate(const Model& model, const Piece& piece, Plate& plate, float* tileTopV,
               float* tileBottomV)
{
    if (piece.count != 68) return false;
    std::vector<Point> points;
    float top = 1.0f, bottom = 0.0f;
    for (int i = 0; i < piece.count; ++i) {
        const Point point = model.Read(piece.vertices + i * kVertexSize);
        // RANDOM ONE's own tile is drawn from v 0.24 down; the plate from a
        // clear corner of the texture above that.
        if (point.v < 0.2f) {
            points.push_back(point);
        } else {
            top = std::min(top, point.v);
            bottom = std::max(bottom, point.v);
        }
    }
    if (points.size() != 44) return false;
    plate.columns = Levels(points, &Point::x);
    plate.rows = Levels(points, &Point::y);
    if (plate.columns.size() != 11 || plate.rows.size() != 4) return false;
    for (const Point& point : points) {
        uint8_t*& slot =
            plate.vertex[LevelOf(plate.columns, point.x)][LevelOf(plate.rows, point.y)];
        if (slot) return false;
        slot = point.vertex;
    }
    if (tileTopV) *tileTopV = top;
    if (tileBottomV) *tileBottomV = bottom;
    return true;
}

// A cursor-frame model: its piece for one of the two cells (a tile's 6 x 4
// vertices, kept on RANDOM ONE) takes the plate's vertices for that cell
// whole, position and skinning, so it bends with the page there; only the
// texture coordinates stay a tile's.
bool LayPieceOnPlate(const Model& model, const Piece& piece, const Plate& plate, int firstColumn,
                     float tileTopV, float tileBottomV)
{
    if (piece.count != 24) return false;
    std::vector<Point> points;
    for (int i = 0; i < piece.count; ++i)
        points.push_back(model.Read(piece.vertices + i * kVertexSize));
    const std::vector<float> columns = Levels(points, &Point::x), rows = Levels(points, &Point::y);
    if (columns.size() != 6 || rows.size() != 4) return false;
    const float left = plate.columns[firstColumn], right = plate.columns[firstColumn + 5];
    const float bottom = plate.rows[0], top = plate.rows[3];
    uint8_t moved[24][kVertexSize];
    for (int i = 0; i < piece.count; ++i) {
        const uint8_t* source = plate.vertex[firstColumn + LevelOf(columns, points[i].x)]
                                            [LevelOf(rows, points[i].y)];
        std::memcpy(moved[i], source, kVertexSize);
        const Point at = model.Read(moved[i]);
        WriteUv(moved[i], (at.x - left) / (right - left),
                tileTopV + (top - at.y) / (top - bottom) * (tileBottomV - tileTopV));
    }
    std::memcpy(piece.vertices, moved, sizeof(moved));
    return true;
}

// A "picked" tag model. Its pieces for the two cells are not tiles but the
// whole of row 0 from cell 1 to RANDOM ONE (16 columns of vertices by 4 rows,
// skinned in place), with the tag's texture drawn once across all of it. The
// texture is drawn across the piece's own cell instead, and the rest of the
// piece from the texture's clear edge.
bool MapTagToCell(const Model& model, const Piece& piece, int firstColumn)
{
    if (piece.count != 64) return false;
    std::vector<Point> points;
    float topV = 1.0f, bottomV = 0.0f;
    for (int i = 0; i < piece.count; ++i) {
        points.push_back(model.Read(piece.vertices + i * kVertexSize));
        topV = std::min(topV, points.back().v);
        bottomV = std::max(bottomV, points.back().v);
    }
    const std::vector<float> columns = Levels(points, &Point::x), rows = Levels(points, &Point::y);
    if (columns.size() != 16 || rows.size() != 4) return false;
    const float left = columns[firstColumn], right = columns[firstColumn + 5];
    const float bottom = rows[0], top = rows[3];
    for (const Point& point : points) {
        const int column = LevelOf(columns, point.x);
        const float u = column <= firstColumn ? 0.0f
                      : column >= firstColumn + 5 ? 1.0f : (point.x - left) / (right - left);
        WriteUv(point.vertex, u, topV + (top - point.y) / (top - bottom) * (bottomV - topV));
    }
    return true;
}

// A piece that cannot be placed: every vertex on the first one's spot, so
// nothing of it is drawn (rather than on RANDOM ONE).
void FoldPiece(const Piece& piece)
{
    for (int i = 1; i < piece.count; ++i)
        std::memcpy(piece.vertices + i * kVertexSize, piece.vertices, 6);
}

// Player 2's tag model carries the two tiles on its pieces for the two cells
// (seen in a run: a tag drawn on one of them lands on its cell).
bool g_tilePiecesReady = false;


void PatchModel(void* resource, uint8_t* vertices, uint32_t bytes)
{
    const char* path = &Field<char>(resource, RMODEL_PATH);
    const uint8_t* meshes = Field<uint8_t*>(resource, RMODEL_MESHES);
    const char* names = Field<char*>(resource, RMODEL_MATERIAL_NAMES);
    const uint32_t meshCount = Field<uint32_t>(resource, RMODEL_MESH_COUNT);
    const uint32_t nameCount = Field<uint32_t>(resource, RMODEL_NAME_COUNT);
    // The book's models have a piece and a material a cell: 26 or 28 of each.
    if (!meshes || !names || meshCount < 26 || meshCount > 28 || nameCount != meshCount) return;
    Model model;
    std::memcpy(model.min, &Field<float>(resource, RMODEL_BOUNDS_MIN), sizeof(model.min));
    std::memcpy(model.max, &Field<float>(resource, RMODEL_BOUNDS_MAX), sizeof(model.max));
    if (!(model.max[0] < 0.0f)) return; // the left page's models only

    Piece cells[28];
    for (uint32_t i = 0; i < meshCount; ++i) {
        const uint8_t* mesh = meshes + i * kMeshSize;
        const uint32_t material = (*reinterpret_cast<const uint32_t*>(mesh + MESH_ID) >> 12) & 0xFFF;
        if (mesh[MESH_STRIDE] != kVertexSize || material >= nameCount) return;
        // Material names end in "__mNN_", NN the cell.
        char name[0x80];
        std::memcpy(name, names + material * 0x80, sizeof(name));
        name[sizeof(name) - 1] = '\0';
        const char* tag = nullptr;
        for (const char* at = name; (at = std::strstr(at, "__m")) != nullptr; at += 3) tag = at;
        if (!tag || tag[3] < '0' || tag[3] > '9' || tag[4] < '0' || tag[4] > '9') return;
        const int cell = (tag[3] - '0') * 10 + (tag[4] - '0');
        const uint32_t count = *reinterpret_cast<const uint16_t*>(mesh + MESH_VERTEX_COUNT);
        const uint64_t start = *reinterpret_cast<const uint32_t*>(mesh + MESH_VERTEX_OFFSET) +
            static_cast<uint64_t>(*reinterpret_cast<const uint32_t*>(mesh + MESH_FIRST_VERTEX)) *
                kVertexSize;
        if (cell >= 28 || start + static_cast<uint64_t>(count) * kVertexSize > bytes) return;
        cells[cell] = {vertices + start, static_cast<int>(count)};
    }
    if (!cells[0].vertices) return;
    // (The path is the resource's own, set before it is read. Should it not
    // be, the pieces' own shape still tells the book's models apart.)
    if (path[0] && !std::strstr(path, "chs_meku_")) return;

    // Only the highlight models have pieces for the two cells. (The face
    // model has none: its plate over them was tried for the tiles and is not
    // drawn, so nothing is done to it.)
    if (!cells[7].vertices || !cells[14].vertices) return;

    Plate plate;
    float tileTop = 0.0f, tileBottom = 1.0f;
    if (FindPlate(model, cells[0], plate, &tileTop, &tileBottom)) {
        // Cell 1 is piece 14 and cell 2 piece 7: the pieces are numbered
        // column by column from the book's spine.
        const bool first = LayPieceOnPlate(model, cells[14], plate, 0, tileTop, tileBottom);
        const bool second = LayPieceOnPlate(model, cells[7], plate, 5, tileTop, tileBottom);
        HookLog("RosterCells: cursor model \"%.63s\": pieces laid on the two cells (%d, %d)\n",
                path, first ? 1 : 0, second ? 1 : 0);
    } else if (path[0] && std::strstr(path, "chs_meku_seld2_a")) {
        // Player 2's tags: these two pieces carry the tiles.
        const bool first = MapTagToCell(model, cells[14], 0);
        const bool second = MapTagToCell(model, cells[7], 5);
        if (!first) FoldPiece(cells[14]);
        if (!second) FoldPiece(cells[7]);
        g_tilePiecesReady = first && second;
        HookLog("RosterCells: tag model \"%.63s\": a tile's place on each of the two cells "
                "(%d, %d)\n", path, first ? 1 : 0, second ? 1 : 0);
    } else if (path[0] && std::strstr(path, "chs_meku_sel")) {
        // Player 1's tags are under the tiles, and the glow's materials for
        // these two cells have none of the animations the game lights the
        // others with: neither can be shown. Left as they are they would be
        // drawn along the row and on RANDOM ONE when the game lights them
        // (a picked Galactus, a cursor on either cell), so they are folded.
        FoldPiece(cells[7]);
        FoldPiece(cells[14]);
        HookLog("RosterCells: \"%.63s\": pieces for the two cells folded away\n", path);
    }
}

// The model being read on this thread. Archives are read on loader threads.
DWORD g_readingModel = TLS_OUT_OF_INDEXES;

using Convert = uint64_t(__fastcall*)(void*, void*);
using Read = uint64_t(__fastcall*)(void*, void*, uint32_t);
Convert g_originalConvert = nullptr;
Read g_originalRead = nullptr;

uint64_t __fastcall Hook_Convert(void* model, void* stream)
{
    TlsSetValue(g_readingModel, model);
    const uint64_t result = g_originalConvert(model, stream);
    TlsSetValue(g_readingModel, nullptr);
    return result;
}

uint64_t __fastcall Hook_Read(void* reader, void* destination, uint32_t bytes)
{
    const uint64_t result = g_originalRead(reader, destination, bytes);
    void* model = TlsGetValue(g_readingModel);
    // The one read of that size is the vertex data, just put in the buffer.
    if (model && destination && bytes >= kVertexSize &&
        bytes == Field<uint32_t>(model, RMODEL_VERTEX_BYTES)) {
        TlsSetValue(g_readingModel, nullptr);
        PatchModel(model, static_cast<uint8_t*>(destination), bytes);
    }
    return result;
}

// ---------------------------------------------------------------------------
// The tiles' art
// ---------------------------------------------------------------------------
struct Image {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    uint8_t* At(int x, int y) { return rgba.data() + (static_cast<size_t>(y) * width + x) * 4; }
    const uint8_t* At(int x, int y) const
    {
        return rgba.data() + (static_cast<size_t>(y) * width + x) * 4;
    }
};

bool ReadGameFile(const char* relative, std::vector<uint8_t>& out)
{
    char path[MAX_PATH + 160] = {};
    const DWORD length = GetModuleFileNameA(nullptr, path, MAX_PATH);
    char* slash = length > 0 && length < MAX_PATH ? std::strrchr(path, '\\') : nullptr;
    if (!slash) return false;
    snprintf(slash + 1, sizeof(path) - static_cast<size_t>(slash + 1 - path), "nativePCx64\\%s",
             relative);
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20);
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        ok = ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &read, nullptr) &&
             read == out.size();
    }
    CloseHandle(file);
    return ok;
}

uint8_t ClampByte(float value)
{
    return static_cast<uint8_t>(value < 0.0f ? 0.0f : value > 255.0f ? 255.0f : value + 0.5f);
}

// A rectangle of a TEX resource of the faces' format, as straight RGBA. The
// rectangle is widened to whole 4 x 4 blocks; `image` is what was decoded,
// its corner at (*originX, *originY).
bool DecodeTex(const uint8_t* tex, size_t size, int x0, int y0, int x1, int y1, Image& image,
               int* originX, int* originY)
{
    if (size < 0x18 || std::memcmp(tex, "TEX\0", 4) != 0) return false;
    uint32_t dims, info, start;
    std::memcpy(&dims, tex + 8, 4);
    std::memcpy(&info, tex + 12, 4);
    std::memcpy(&start, tex + 16, 4);
    const int width = (dims >> 6) & 0x1FFF, height = (dims >> 19) & 0x1FFF;
    if (((info >> 8) & 0xFF) != kTexFormatFace || width < 4 || height < 4 || (width & 3) ||
        (height & 3))
        return false;
    const size_t blocksWide = static_cast<size_t>(width) / 4;
    if (start > size || (size - start) / 16 < blocksWide * (static_cast<size_t>(height) / 4))
        return false;
    x0 = std::max(0, x0) & ~3;
    y0 = std::max(0, y0) & ~3;
    x1 = std::min(width, (x1 + 3) & ~3);
    y1 = std::min(height, (y1 + 3) & ~3);
    if (x0 >= x1 || y0 >= y1) return false;
    image.width = x1 - x0;
    image.height = y1 - y0;
    image.rgba.assign(static_cast<size_t>(image.width) * image.height * 4, 0);
    const auto expand = [](uint16_t color, int out[3]) {
        out[0] = (color >> 11) * 255 / 31;
        out[1] = ((color >> 5) & 63) * 255 / 63;
        out[2] = (color & 31) * 255 / 31;
    };
    for (int by = y0 / 4; by < y1 / 4; ++by) {
        for (int bx = x0 / 4; bx < x1 / 4; ++bx) {
            const uint8_t* block = tex + start + (static_cast<size_t>(by) * blocksWide + bx) * 16;
            // The alpha block holds Y.
            int luma[8] = {block[0], block[1]};
            for (int i = 1; i < 7; ++i)
                luma[i + 1] = luma[0] > luma[1] ? (luma[0] * (7 - i) + luma[1] * i) / 7
                            : i < 5 ? (luma[0] * (5 - i) + luma[1] * i) / 5 : i == 5 ? 0 : 255;
            uint64_t lumaBits = 0;
            std::memcpy(&lumaBits, block + 2, 6);
            // The color block holds Cr, alpha, Cb.
            uint16_t c0, c1;
            uint32_t colorBits;
            std::memcpy(&c0, block + 8, 2);
            std::memcpy(&c1, block + 10, 2);
            std::memcpy(&colorBits, block + 12, 4);
            int palette[4][3];
            expand(c0, palette[0]);
            expand(c1, palette[1]);
            for (int i = 0; i < 3; ++i) {
                palette[2][i] = (2 * palette[0][i] + palette[1][i]) / 3;
                palette[3][i] = (palette[0][i] + 2 * palette[1][i]) / 3;
            }
            for (int i = 0; i < 16; ++i) {
                const int* chroma = palette[(colorBits >> (2 * i)) & 3];
                const float y = static_cast<float>(luma[(lumaBits >> (3 * i)) & 7]);
                const float cr = static_cast<float>(chroma[0] - 128);
                const float cb = static_cast<float>(chroma[2] - 128);
                uint8_t* pixel = image.At(bx * 4 + i % 4 - x0, by * 4 + i / 4 - y0);
                pixel[0] = ClampByte(y + 1.402f * cr);
                pixel[1] = ClampByte(y - 0.344f * cb - 0.714f * cr);
                pixel[2] = ClampByte(y + 1.772f * cb);
                pixel[3] = static_cast<uint8_t>(chroma[1]);
            }
        }
    }
    if (originX) *originX = x0;
    if (originY) *originY = y0;
    return true;
}

// A face from the roster's loose files, in the game's language ("typeC" art).
bool LoadFace(const char* name, Image& image)
{
    char base[160], localized[0x108] = {}, relative[0x120];
    snprintf(base, sizeof(base), "ui\\chs\\chs_face_a\\chs_cs_f\\%s_BM_HQ_NOMIP", name);
    using Compose = void(__fastcall*)(int, const char*, char*, char);
    Native<Compose>(COMPOSE_LOCALIZED_NAME)(1, base, localized, 1);
    std::vector<uint8_t> file;
    snprintf(relative, sizeof(relative), "%s.tex", localized);
    if (!localized[0] || !ReadGameFile(relative, file)) {
        snprintf(relative, sizeof(relative), "%s_typeC.tex", base);
        if (!ReadGameFile(relative, file)) return false;
    }
    return DecodeTex(file.data(), file.size(), 0, 0, kFaceSize, kFaceSize, image, nullptr,
                     nullptr) &&
           image.width == kFaceSize && image.height == kFaceSize;
}

// Galactus's face, from his second gallery picture (1280 x 720, alone in its
// archive): the rectangle the tile shows, which is as wide for its height as
// the inside of a tile's frame.
constexpr int kHeadLeft = 560, kHeadTop = 191, kHeadRight = 762, kHeadBottom = 328;

// A rectangle of the one texture a gallery archive holds.
bool LoadGalleryArt(const char* archive, int left, int top, int right, int bottom, Image& image,
                    int* originX, int* originY)
{
    std::vector<uint8_t> arc;
    if (!ReadGameFile(archive, arc) || arc.size() < 8 ||
        std::memcmp(arc.data(), "ARC\0", 4) != 0)
        return false;
    uint16_t count;
    std::memcpy(&count, arc.data() + 6, 2);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t entry = 8 + static_cast<size_t>(i) * 80;
        if (entry + 80 > arc.size()) return false;
        uint32_t type, packed, size, start;
        std::memcpy(&type, arc.data() + entry + 64, 4);
        std::memcpy(&packed, arc.data() + entry + 68, 4);
        std::memcpy(&size, arc.data() + entry + 72, 4);
        std::memcpy(&start, arc.data() + entry + 76, 4);
        size &= 0x1FFFFFFF;
        if (type != kArcTextureType) continue;
        if (packed < 6 || start > arc.size() || packed > arc.size() - start ||
            size > (32u << 20))
            return false;
        // A zlib stream: two bytes of header, then deflate.
        std::vector<uint8_t> tex(size);
        if (!zip::Inflate(arc.data() + start + 2, packed - 2, tex.data(), tex.size()))
            return false;
        return DecodeTex(tex.data(), tex.size(), left, top, right, bottom, image, originX,
                         originY);
    }
    return false;
}

bool LoadGalactusHead(Image& image, int* originX, int* originY)
{
    return LoadGalleryArt("ui\\gallery\\gallery_art_chr51_01.arc", kHeadLeft, kHeadTop,
                          kHeadRight, kHeadBottom, image, originX, originY);
}

// Galactus's silhouette for the player card, as every character has one
// (b_<name>99: 512 x 512, the upper body in a grey that darkens downwards on
// a clear ground). Cut from his first gallery picture (2048 x 2048, the whole
// figure on plain white, which is opaque): head, horns and chest. The ground
// is the white that can be reached from the rectangle's edge; white inside
// his outline stays part of him.
constexpr int kCardSize = 512;
constexpr int kBodyLeft = 560, kBodyTop = 50, kBodyRight = 1440, kBodyBottom = 930;

bool BuildGalactusSilhouette(std::vector<uint8_t>& rgba, bool color)
{
    Image body;
    int originX = 0, originY = 0;
    if (!LoadGalleryArt("ui\\gallery\\gallery_art_chr51_00.arc", kBodyLeft, kBodyTop, kBodyRight,
                        kBodyBottom, body, &originX, &originY))
        return false;
    std::vector<uint8_t> ground(static_cast<size_t>(body.width) * body.height, 0);
    {
        const auto white = [&](int x, int y) {
            const uint8_t* pixel = body.At(x, y);
            return pixel[0] > 232 && pixel[1] > 232 && pixel[2] > 232;
        };
        std::vector<int> pending;
        const auto visit = [&](int x, int y) {
            if (x < 0 || y < 0 || x >= body.width || y >= body.height) return;
            uint8_t& mark = ground[static_cast<size_t>(y) * body.width + x];
            if (mark || !white(x, y)) return;
            mark = 1;
            pending.push_back(y * body.width + x);
        };
        for (int x = 0; x < body.width; ++x) {
            visit(x, 0);
            visit(x, body.height - 1);
        }
        for (int y = 0; y < body.height; ++y) {
            visit(0, y);
            visit(body.width - 1, y);
        }
        while (!pending.empty()) {
            const int at = pending.back();
            pending.pop_back();
            const int x = at % body.width, y = at / body.width;
            visit(x - 1, y);
            visit(x + 1, y);
            visit(x, y - 1);
            visit(x, y + 1);
        }
    }
    rgba.assign(static_cast<size_t>(kCardSize) * kCardSize * 4, 0);
    // Where the other silhouettes sit in their 512 x 512.
    constexpr int kLeft = 56, kTop = 40, kRight = 456, kBottom = 440;
    for (int y = kTop; y < kBottom; ++y) {
        const float sy0 = kBodyTop + static_cast<float>(y - kTop) / (kBottom - kTop) *
                                         (kBodyBottom - kBodyTop);
        const float sy1 = kBodyTop + static_cast<float>(y + 1 - kTop) / (kBottom - kTop) *
                                         (kBodyBottom - kBodyTop);
        // The grey of the game's own, top to bottom.
        const float depth = static_cast<float>(y - kTop) / (kBottom - kTop);
        const uint8_t shade[3] = {ClampByte(114.0f - 52.0f * depth), ClampByte(130.0f - 56.0f * depth),
                                  ClampByte(114.0f - 54.0f * depth)};
        for (int x = kLeft; x < kRight; ++x) {
            const float sx0 = kBodyLeft + static_cast<float>(x - kLeft) / (kRight - kLeft) *
                                              (kBodyRight - kBodyLeft);
            const float sx1 = kBodyLeft + static_cast<float>(x + 1 - kLeft) / (kRight - kLeft) *
                                              (kBodyRight - kBodyLeft);
            float alpha = 0.0f, sum[3] = {};
            int samples = 0;
            for (int sy = static_cast<int>(sy0); sy < static_cast<int>(std::ceil(sy1)); ++sy) {
                for (int sx = static_cast<int>(sx0); sx < static_cast<int>(std::ceil(sx1)); ++sx) {
                    const int ix = sx - originX, iy = sy - originY;
                    ++samples;
                    if (ix < 0 || iy < 0 || ix >= body.width || iy >= body.height) continue;
                    if (ground[static_cast<size_t>(iy) * body.width + ix]) continue;
                    alpha += 1.0f;
                    for (int i = 0; i < 3; ++i) sum[i] += body.At(ix, iy)[i];
                }
            }
            uint8_t* pixel = rgba.data() + (static_cast<size_t>(y) * kCardSize + x) * 4;
            if (color && alpha > 0.0f) {
                for (int i = 0; i < 3; ++i) pixel[i] = ClampByte(sum[i] / alpha);
            } else {
                std::memcpy(pixel, shade, 3);
            }
            pixel[3] = samples ? ClampByte(alpha / samples * 255.0f) : 0;
        }
    }
    return true;
}

// Galactus's tile, laid out as a face is: the frame the roster's tiles have,
// in the color of the "UNKNOWN" tile's, and his head inside it.
bool BuildGalactusFace(const Image& unknown, Image& face)
{
    Image head;
    int originX = 0, originY = 0;
    if (!LoadGalactusHead(head, &originX, &originY)) return false;
    face.width = face.height = kFaceSize;
    face.rgba.assign(static_cast<size_t>(kFaceSize) * kFaceSize * 4, 0);
    // The frame of the game's tiles, measured on the "UNKNOWN" one: columns
    // 6..121 by rows 42..121, two pixels thick.
    constexpr int kFrameLeft = 6, kFrameTop = 42, kFrameRight = 122, kFrameBottom = 122;
    constexpr int kFrameWidth = 2;
    uint8_t frame[3] = {228, 234, 228};
    if (const uint8_t* sample = unknown.At(64, kFrameTop); sample[3] > 200)
        std::memcpy(frame, sample, 3);
    const float ground[3] = {214.0f, 208.0f, 236.0f};
    const int left = kFrameLeft + kFrameWidth, top = kFrameTop + kFrameWidth;
    const int right = kFrameRight - kFrameWidth, bottom = kFrameBottom - kFrameWidth;
    for (int y = kFrameTop; y < kFrameBottom; ++y) {
        for (int x = kFrameLeft; x < kFrameRight; ++x) {
            uint8_t* pixel = face.At(x, y);
            pixel[3] = 255;
            if (x < left || x >= right || y < top || y >= bottom) {
                std::memcpy(pixel, frame, 3);
                continue;
            }
            // The mean of the picture's pixels this one covers, over the ground.
            const float sx0 = kHeadLeft + static_cast<float>(x - left) / (right - left) *
                                              (kHeadRight - kHeadLeft);
            const float sx1 = kHeadLeft + static_cast<float>(x + 1 - left) / (right - left) *
                                              (kHeadRight - kHeadLeft);
            const float sy0 = kHeadTop + static_cast<float>(y - top) / (bottom - top) *
                                             (kHeadBottom - kHeadTop);
            const float sy1 = kHeadTop + static_cast<float>(y + 1 - top) / (bottom - top) *
                                             (kHeadBottom - kHeadTop);
            float sum[3] = {}, alpha = 0.0f;
            int samples = 0;
            for (int sy = static_cast<int>(sy0); sy < static_cast<int>(std::ceil(sy1)); ++sy) {
                for (int sx = static_cast<int>(sx0); sx < static_cast<int>(std::ceil(sx1)); ++sx) {
                    const int ix = sx - originX, iy = sy - originY;
                    ++samples;
                    if (ix < 0 || iy < 0 || ix >= head.width || iy >= head.height) continue;
                    const uint8_t* source = head.At(ix, iy);
                    const float a = source[3] / 255.0f;
                    for (int i = 0; i < 3; ++i) sum[i] += source[i] * a;
                    alpha += a;
                }
            }
            if (samples == 0) samples = 1;
            const float cover = alpha / samples;
            for (int i = 0; i < 3; ++i)
                pixel[i] = ClampByte(sum[i] / samples + ground[i] * (1.0f - cover));
        }
    }
    return true;
}

// The two tiles' textures (NONE, Galactus), made once and kept for the life
// of the process: the materials they are put on may outlive the session that
// asked for them.
void* g_tiles[2] = {};
bool g_tilesFailed = false;

void* CreateFaceTexture(const Image& face)
{
    std::vector<uint8_t> encoded(static_cast<size_t>(kFaceSize) * kFaceSize);
    lobby::EncodeIconFormat(face.rgba.data(), kFaceSize, kFaceSize, encoded.data());
    using Allocate = void*(__fastcall*)(size_t, uint32_t);
    using Construct = void*(__fastcall*)(void*, uint16_t, uint32_t, uint8_t, uint32_t, uint32_t,
                                         int32_t, uint32_t, void*, uint32_t, void*);
    void* memory = Native<Allocate>(NDRAW_TEXTURE_ALLOC)(NDRAW_TEXTURE_SIZE, 0x10);
    return memory ? Native<Construct>(NDRAW_TEXTURE_CTOR)(memory, kFaceSize, kFaceSize, 1, 1,
                                                          kTexFormatFace, 0, 0, nullptr, 0,
                                                          encoded.data())
                  : nullptr;
}

bool TileTextures()
{
    if (g_tiles[0] && g_tiles[1]) return true;
    if (g_tilesFailed) return false;
    Image unknown, galactus;
    if (!LoadFace("f_Hatena", unknown)) {
        g_tilesFailed = true;
        HookLog("RosterCells: the roster's UNKNOWN face could not be read\n");
        return false;
    }
    if (!BuildGalactusFace(unknown, galactus)) {
        HookLog("RosterCells: Galactus's gallery picture could not be read; his tile is the "
                "UNKNOWN one\n");
        galactus = unknown;
    }
    g_tiles[0] = CreateFaceTexture(unknown);
    g_tiles[1] = CreateFaceTexture(galactus);
    if (!g_tiles[0] || !g_tiles[1]) {
        g_tilesFailed = true;
        HookLog("RosterCells: the tiles' textures could not be created\n");
        return false;
    }
    HookLog("RosterCells: tile textures made (%p, %p)\n", g_tiles[0], g_tiles[1]);
    return true;
}

bool g_installed = false;
void* g_shownMaterial = nullptr;

// The card silhouette's texture and the texture resource it was put in.
void* g_cardTexture[2] = {}; // silhouette, color
void* g_cardHost[2] = {};
bool g_cardFailed = false;
constexpr size_t RTEXTURE_GPU_TEXTURE = 0xE0;
constexpr uintptr_t RESOURCE_ADD_REF = 0x14050D100; // cResource__addRef

// While the tiles are shown: the background whose book has them, and when it
// was last asked for (the caller asks every tick).
void* g_shownBackground = nullptr;
ULONGLONG g_shownTick = 0;

bool TilesShownOn(void* background)
{
    return background && background == g_shownBackground &&
           GetTickCount64() - g_shownTick < 500;
}

// The background darkens a tag piece every frame its cell's character is not
// one that player has picked. While the two pieces carry the tiles they are
// kept lit instead.
using SetCellColor = void(__fastcall*)(void*, uint32_t, uint64_t, const float*);
SetCellColor g_originalSetCellColor = nullptr;
uint32_t g_litCalls = 0;

void __fastcall Hook_SetCellColor(void* background, uint32_t model, uint64_t cell,
                                  const float* color)
{
    alignas(16) static const float kLit[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const uint32_t piece = static_cast<uint32_t>(cell);
    if (model == kTagModelP2 && (piece == 7 || piece == 14) && TilesShownOn(background)) {
        color = kLit;
        if (++g_litCalls == 1) HookLog("RosterCells: the game's call for piece %u is lit\n", piece);
    }
    g_originalSetCellColor(background, model, cell, color);
}

void* FindMaterial(void* scheduler, const char* model, int32_t cell)
{
    using FindModel = void*(__fastcall*)(void*, const char*);
    using FindMaterialFn = void*(__fastcall*)(void*, int32_t);
    void* unit = Native<FindModel>(SCHEDULER_FIND_MODEL)(scheduler, model);
    return unit ? Native<FindMaterialFn>(MODEL_FIND_MATERIAL)(unit, cell) : nullptr;
}

void SetColor(void* material, const float* color)
{
    using SetColorFn = void(__fastcall*)(void*, const float*);
    (*reinterpret_cast<SetColorFn*>(*reinterpret_cast<uint8_t**>(material) +
                                    MATERIAL_VT_SET_COLOR))(material, color);
}

} // namespace

bool Install()
{
    if (g_installed) return true;
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) return false;
    g_readingModel = TlsAlloc();
    if (g_readingModel == TLS_OUT_OF_INDEXES) return false;
    const auto hook = [](uintptr_t address, void* detour, void** original) {
        void* target = reinterpret_cast<void*>(_addr(address));
        MH_STATUS status = MH_CreateHook(target, detour, original);
        if (status == MH_OK) status = MH_EnableHook(target);
        return status == MH_OK;
    };
    // The reader first: the model hook only marks the thread for it.
    const bool ok = hook(DATAREADER_READ, reinterpret_cast<void*>(&Hook_Read),
                         reinterpret_cast<void**>(&g_originalRead)) &&
                    hook(RMODEL_CONVERT, reinterpret_cast<void*>(&Hook_Convert),
                         reinterpret_cast<void**>(&g_originalConvert)) &&
                    hook(BGMAIN_SET_CELL_COLOR, reinterpret_cast<void*>(&Hook_SetCellColor),
                         reinterpret_cast<void**>(&g_originalSetCellColor));
    if (!ok) HookLog("RosterCells: hooks failed; the book is left as it is\n");
    g_installed = ok;
    return ok;
}

bool HostGalactusCard(void* host, bool color)
{
    void*& texture = g_cardTexture[color ? 1 : 0];
    void*& hosted = g_cardHost[color ? 1 : 0];
    if (!host || g_cardFailed) return false;
    if (hosted == host && Field<void*>(host, RTEXTURE_GPU_TEXTURE) == texture) return true;
    if (!Field<void*>(host, RTEXTURE_GPU_TEXTURE)) return false; // not loaded yet
    if (!texture) {
        std::vector<uint8_t> rgba;
        if (!BuildGalactusSilhouette(rgba, color)) {
            g_cardFailed = true;
            HookLog("RosterCells: Galactus's gallery picture could not be read; no card "
                    "picture\n");
            return false;
        }
        std::vector<uint8_t> encoded(static_cast<size_t>(kCardSize) * kCardSize);
        lobby::EncodeIconFormat(rgba.data(), kCardSize, kCardSize, encoded.data());
        using Allocate = void*(__fastcall*)(size_t, uint32_t);
        using Construct = void*(__fastcall*)(void*, uint16_t, uint32_t, uint8_t, uint32_t,
                                             uint32_t, int32_t, uint32_t, void*, uint32_t, void*);
        void* memory = Native<Allocate>(NDRAW_TEXTURE_ALLOC)(NDRAW_TEXTURE_SIZE, 0x10);
        texture = memory
            ? Native<Construct>(NDRAW_TEXTURE_CTOR)(memory, kCardSize, kCardSize, 1, 1,
                                                    kTexFormatFace, 0, 0, nullptr, 0, encoded.data())
            : nullptr;
        if (!texture) {
            g_cardFailed = true;
            return false;
        }
    }
    if (hosted != host) {
        // Kept for good: the resource must not be destroyed with this
        // texture in it, and nothing else draws this flag.
        using AddRef = void(__fastcall*)(void*);
        Native<AddRef>(RESOURCE_ADD_REF)(host);
        hosted = host;
    }
    Field<void*>(host, RTEXTURE_GPU_TEXTURE) = texture;
    HookLog("RosterCells: Galactus's card %s is in its host texture (%p)\n",
            color ? "picture" : "silhouette", host);
    return true;
}

void ShowTiles(void* background)
{
    if (!g_installed || !background) return;
    void* scheduler = Field<void*>(background, BGMAIN_SCHEDULER);
    // Only pieces that were read with a tile's place on their own cell: any
    // other would smear the art along the row.
    if (!scheduler || !g_tilePiecesReady || !TileTextures()) return;
    static const int kPiece[2] = {14, 7}; // cell 1 (NONE), cell 2 (Galactus)
    alignas(16) static const float kLit[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    bool shown = true;
    void* first = nullptr;
    for (int i = 0; i < 2; ++i) {
        void* material = FindMaterial(scheduler, "chs_meku_seld2_a", kPiece[i]);
        if (!material) return;
        if (!first) first = material;
        using SearchState = void*(__fastcall*)(void*, uint32_t, uint32_t);
        void* state = Native<SearchState>(MATERIAL_SEARCH_STATE)(material, 3, kBaseMapState);
        if (state && Field<void*>(state, 8) != g_tiles[i]) {
            using SetTexture = void(__fastcall*)(void*, void*);
            (*reinterpret_cast<SetTexture*>(*reinterpret_cast<uint8_t**>(material) +
                                            MATERIAL_VT_SET_TEXTURE))(material, g_tiles[i]);
        }
        shown = shown && state && Field<void*>(state, 8) == g_tiles[i];
        // Lit here as well as in the game's own calls (Hook_SetCellColor),
        // which only come for cells whose content the background knows.
        if (shown) SetColor(material, kLit);
    }
    if (!shown) return;
    if (first != g_shownMaterial) {
        g_litCalls = 0;
        HookLog("RosterCells: tiles on the book (materials from %p)\n", first);
    }
    g_shownMaterial = first;
    g_shownBackground = background;
    g_shownTick = GetTickCount64();
}

} // namespace rostercells
