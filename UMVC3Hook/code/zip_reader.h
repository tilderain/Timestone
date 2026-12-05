#pragma once

// Reads the release ZIP: stored and deflate-compressed files, which is what
// zip, 7-Zip, Compress-Archive and Explorer write. Shared by the plugin's
// updater and both installers, and nothing here touches the operating
// system, so it behaves the same on Windows, under Wine and on Linux.
//
// The archive is always whole in memory and already checked against the
// SHA-256 GitHub lists for it; every read here is still bounds-checked, and
// an unpacked file is checked against the CRC-32 the archive records for it.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace zip {

// ---------------------------------------------------------------------------
// Inflate (RFC 1951) of a whole stream into a buffer of the known size.
// ---------------------------------------------------------------------------
namespace detail {

struct Bits {
    const unsigned char* in;
    size_t inSize;
    size_t inPos = 0;
    uint32_t hold = 0;
    int held = 0;
    bool ended = false; // asked for more than the stream has

    uint32_t Take(int count)
    {
        while (held < count) {
            if (inPos == inSize) {
                ended = true;
                return 0;
            }
            hold |= static_cast<uint32_t>(in[inPos++]) << held;
            held += 8;
        }
        const uint32_t value = hold & ((1u << count) - 1);
        hold >>= count;
        held -= count;
        return value;
    }
};

// A canonical Huffman code: how many codes there are of each length, and the
// symbols in code order.
struct Huffman {
    uint16_t count[16];
    uint16_t symbol[288];
};

// Returns 0 for a complete code, a positive number for an incomplete one and
// a negative number for lengths that are not a code at all.
inline int BuildHuffman(Huffman& code, const uint8_t* lengths, int symbols)
{
    memset(code.count, 0, sizeof(code.count));
    for (int i = 0; i < symbols; ++i) ++code.count[lengths[i]];
    int left = 1;
    for (int length = 1; length < 16; ++length) {
        left = (left << 1) - code.count[length];
        if (left < 0) return left;
    }
    uint16_t offset[16];
    offset[1] = 0;
    for (int length = 1; length < 15; ++length)
        offset[length + 1] = static_cast<uint16_t>(offset[length] + code.count[length]);
    for (int i = 0; i < symbols; ++i)
        if (lengths[i]) code.symbol[offset[lengths[i]]++] = static_cast<uint16_t>(i);
    return left;
}

// The next symbol, or -1 if the bits are no code or the stream ended.
inline int Decode(Bits& bits, const Huffman& code)
{
    int value = 0, first = 0, index = 0;
    for (int length = 1; length < 16; ++length) {
        value |= static_cast<int>(bits.Take(1));
        if (bits.ended) return -1;
        const int count = code.count[length];
        if (value - count < first) return code.symbol[index + (value - first)];
        index += count;
        first = (first + count) << 1;
        value <<= 1;
    }
    return -1;
}

} // namespace detail

// True if `in` is one complete deflate stream that unpacks to exactly
// `outSize` bytes.
inline bool Inflate(const unsigned char* in, size_t inSize, unsigned char* out, size_t outSize)
{
    using namespace detail;
    static const uint16_t kLengthBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,
                                             15, 17, 19, 23, 27, 31, 35, 43, 51,  59,
                                             67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                             2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t kDistanceBase[30] = {1,    2,    3,    4,    5,    7,    9,    13,
                                               17,   25,   33,   49,   65,   97,   129,  193,
                                               257,  385,  513,  769,  1025, 1537, 2049, 3073,
                                               4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t kDistanceExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                               6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const uint8_t kCodeLengthOrder[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                 11, 4,  12, 3, 13, 2, 14, 1, 15};

    Bits bits{in, inSize};
    size_t outPos = 0;
    Huffman literals, distances;
    for (bool last = false; !last;) {
        last = bits.Take(1) != 0;
        const uint32_t type = bits.Take(2);
        if (bits.ended) return false;

        if (type == 0) { // stored: the rest of this byte is skipped
            bits.hold = 0;
            bits.held = 0;
            if (inSize - bits.inPos < 4) return false;
            const size_t length = in[bits.inPos] | (in[bits.inPos + 1] << 8);
            const size_t check = in[bits.inPos + 2] | (in[bits.inPos + 3] << 8);
            bits.inPos += 4;
            if ((length ^ check) != 0xffff || length > inSize - bits.inPos ||
                length > outSize - outPos)
                return false;
            if (length) memcpy(out + outPos, in + bits.inPos, length);
            bits.inPos += length;
            outPos += length;
            continue;
        }

        if (type == 1) { // the fixed codes
            uint8_t lengths[288];
            memset(lengths, 8, 144);
            memset(lengths + 144, 9, 112);
            memset(lengths + 256, 7, 24);
            memset(lengths + 280, 8, 8);
            BuildHuffman(literals, lengths, 288);
            memset(lengths, 5, 30);
            BuildHuffman(distances, lengths, 30);
        } else if (type == 2) { // codes described in the stream
            const int literalCount = static_cast<int>(bits.Take(5)) + 257;
            const int distanceCount = static_cast<int>(bits.Take(5)) + 1;
            const int lengthCodes = static_cast<int>(bits.Take(4)) + 4;
            if (bits.ended || literalCount > 286 || distanceCount > 30) return false;
            uint8_t lengths[286 + 30] = {};
            for (int i = 0; i < lengthCodes; ++i)
                lengths[kCodeLengthOrder[i]] = static_cast<uint8_t>(bits.Take(3));
            Huffman lengthCode;
            if (bits.ended || BuildHuffman(lengthCode, lengths, 19) != 0) return false;
            memset(lengths, 0, 19);
            for (int index = 0; index < literalCount + distanceCount;) {
                const int symbol = Decode(bits, lengthCode);
                if (symbol < 0) return false;
                if (symbol < 16) {
                    lengths[index++] = static_cast<uint8_t>(symbol);
                    continue;
                }
                uint8_t repeated = 0;
                int times;
                if (symbol == 16) {
                    if (index == 0) return false;
                    repeated = lengths[index - 1];
                    times = 3 + static_cast<int>(bits.Take(2));
                } else if (symbol == 17) {
                    times = 3 + static_cast<int>(bits.Take(3));
                } else {
                    times = 11 + static_cast<int>(bits.Take(7));
                }
                if (bits.ended || times > literalCount + distanceCount - index) return false;
                while (times--) lengths[index++] = repeated;
            }
            if (!lengths[256]) return false; // no way to end the block
            // An incomplete code is allowed only when it is a single code.
            int built = BuildHuffman(literals, lengths, literalCount);
            if (built < 0 || (built > 0 && literalCount - literals.count[0] != 1)) return false;
            built = BuildHuffman(distances, lengths + literalCount, distanceCount);
            if (built < 0 || (built > 0 && distanceCount - distances.count[0] != 1)) return false;
        } else {
            return false;
        }

        for (;;) {
            int symbol = Decode(bits, literals);
            if (symbol < 0) return false;
            if (symbol < 256) {
                if (outPos == outSize) return false;
                out[outPos++] = static_cast<unsigned char>(symbol);
                continue;
            }
            if (symbol == 256) break;
            symbol -= 257;
            if (symbol >= 29) return false;
            size_t length = kLengthBase[symbol] + bits.Take(kLengthExtra[symbol]);
            symbol = Decode(bits, distances);
            if (symbol < 0 || symbol >= 30) return false;
            const size_t distance = kDistanceBase[symbol] + bits.Take(kDistanceExtra[symbol]);
            if (bits.ended || distance > outPos || length > outSize - outPos) return false;
            // Byte by byte: the copy may run into what it is writing.
            for (; length; --length, ++outPos) out[outPos] = out[outPos - distance];
        }
    }
    return outPos == outSize;
}

inline uint32_t Crc32(const unsigned char* data, size_t size)
{
    uint32_t table[256];
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t value = i;
        for (int bit = 0; bit < 8; ++bit) value = (value >> 1) ^ (0xEDB88320u & (0u - (value & 1)));
        table[i] = value;
    }
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < size; ++i) crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return ~crc;
}

// ---------------------------------------------------------------------------
// The archive
// ---------------------------------------------------------------------------
struct Entry {
    std::string name; // as the archive spells it, folders included
    size_t offset;    // where its (packed) bytes start in the archive
    size_t packed;    // how many there are
    size_t size;      // unpacked
    uint32_t crc;
    uint16_t method; // 0 stored, 8 deflate
    bool encrypted;
};

// Every entry of the archive's directory, each one's bytes known to lie
// inside the archive. False for anything that is not one whole ZIP.
inline bool List(const std::vector<unsigned char>& zip, std::vector<Entry>& entries)
{
    const auto u16 = [&zip](size_t at) {
        return static_cast<size_t>(zip[at]) | (static_cast<size_t>(zip[at + 1]) << 8);
    };
    const auto u32 = [&u16](size_t at) { return u16(at) | (u16(at + 2) << 16); };

    entries.clear();
    if (zip.size() < 22 || zip.size() > 0xffffffffULL) return false;
    const size_t searchStart = zip.size() > 22 + 0xffff ? zip.size() - (22 + 0xffff) : 0;
    size_t eocd = std::string::npos;
    for (size_t pos = zip.size() - 22;; --pos) {
        if (u32(pos) == 0x06054b50) {
            eocd = pos;
            break;
        }
        if (pos == searchStart) break;
    }
    if (eocd == std::string::npos || u16(eocd + 4) != 0 || u16(eocd + 6) != 0 ||
        u16(eocd + 8) != u16(eocd + 10))
        return false;
    const size_t count = u16(eocd + 10), centralSize = u32(eocd + 12);
    size_t cursor = u32(eocd + 16);
    if (cursor > zip.size() || centralSize > zip.size() - cursor) return false;

    for (size_t i = 0; i < count; ++i) {
        if (cursor > zip.size() || zip.size() - cursor < 46 || u32(cursor) != 0x02014b50)
            return false;
        const size_t nameLength = u16(cursor + 28);
        const size_t recordSize = 46 + nameLength + u16(cursor + 30) + u16(cursor + 32);
        if (recordSize > zip.size() - cursor) return false;
        Entry entry;
        entry.name.assign(reinterpret_cast<const char*>(zip.data() + cursor + 46), nameLength);
        entry.encrypted = (u16(cursor + 8) & 1) != 0;
        entry.method = static_cast<uint16_t>(u16(cursor + 10));
        entry.crc = static_cast<uint32_t>(u32(cursor + 16));
        entry.packed = u32(cursor + 20);
        entry.size = u32(cursor + 24);
        // The sizes come from the directory: a local header may leave them
        // to a record after the data.
        const size_t local = u32(cursor + 42);
        if (local > zip.size() || zip.size() - local < 30 || u32(local) != 0x04034b50)
            return false;
        entry.offset = local + 30 + u16(local + 26) + u16(local + 28);
        if (entry.offset > zip.size() || entry.packed > zip.size() - entry.offset) return false;
        entries.push_back(entry);
        cursor += recordSize;
    }
    return true;
}

inline bool CanRead(const Entry& entry)
{
    // Deflate cannot pack tighter than 1032 to 1, so a larger claim is not a
    // size worth allocating.
    return !entry.encrypted &&
           (entry.method == 0 ? entry.packed == entry.size
                              : entry.method == 8 &&
                                    entry.size / 1032 <= entry.packed);
}

// The entry's unpacked bytes. False if it is packed in a way this cannot
// read, or does not unpack to the size and CRC-32 the archive records.
inline bool Read(const std::vector<unsigned char>& zip, const Entry& entry,
                 std::vector<unsigned char>& data)
{
    data.clear();
    if (!CanRead(entry) || entry.offset > zip.size() || entry.packed > zip.size() - entry.offset)
        return false;
    const unsigned char* packed = zip.data() + entry.offset;
    if (entry.method == 0) {
        data.assign(packed, packed + entry.packed);
    } else {
        data.resize(entry.size);
        if (!Inflate(packed, entry.packed, data.data(), data.size())) {
            data.clear();
            return false;
        }
    }
    if (Crc32(data.data(), data.size()) != entry.crc) {
        data.clear();
        return false;
    }
    return true;
}

} // namespace zip
