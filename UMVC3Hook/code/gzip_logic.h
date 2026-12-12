#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// A gzip writer for the logs the mod uploads: one deflate block with the
// fixed Huffman codes (RFC 1951) and matches found through a hash chain.
// Anything that reads gzip reads the result. Free of Windows types so
// tools/test_gzip.py can compile it natively.
namespace GzipLogic {

inline uint32_t Crc32(const uint8_t* data, size_t size)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

struct BitWriter {
    std::vector<uint8_t>& out;
    uint32_t bits = 0;
    int count = 0;
    void Put(uint32_t value, int length)            // least significant bit first
    {
        bits |= value << count;
        count += length;
        for (; count >= 8; count -= 8, bits >>= 8) out.push_back(static_cast<uint8_t>(bits));
    }
    void Code(uint32_t code, int length)            // a Huffman code goes most significant bit first
    {
        uint32_t reversed = 0;
        for (int i = 0; i < length; ++i) reversed |= ((code >> i) & 1) << (length - 1 - i);
        Put(reversed, length);
    }
    void Symbol(int symbol)                         // literal, end of block or length symbol
    {
        if (symbol < 144) Code(0x30 + symbol, 8);
        else if (symbol < 256) Code(0x190 + symbol - 144, 9);
        else if (symbol < 280) Code(symbol - 256, 7);
        else Code(0xC0 + symbol - 280, 8);
    }
    void Flush() { if (count) Put(0, 8 - count); }
};

inline void Gzip(const uint8_t* data, size_t size, std::vector<uint8_t>& out)
{
    static constexpr uint16_t lengthBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr uint8_t lengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr uint16_t distanceBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr uint8_t distanceExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    constexpr size_t kWindow = 32768, kHashSize = 1u << 15, kMaxMatch = 258, kChain = 32;

    out.clear();
    out.reserve(size / 4 + 64);
    for (uint8_t byte : {0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 255}) out.push_back(byte);
    BitWriter writer{out};
    writer.Put(1, 1);                               // the last block
    writer.Put(1, 2);                               // fixed Huffman codes

    // head: the latest position with each hash, plus one; previous: the one before it.
    std::vector<uint32_t> head(kHashSize, 0), previous(kWindow, 0);
    auto hash = [&](size_t at) {
        return ((data[at] << 10) ^ (data[at + 1] << 5) ^ data[at + 2]) & (kHashSize - 1);
    };
    auto remember = [&](size_t at) {
        if (at + 2 >= size) return;
        const uint32_t slot = hash(at);
        previous[at % kWindow] = head[slot];
        head[slot] = static_cast<uint32_t>(at + 1);
    };
    for (size_t at = 0; at < size;) {
        size_t best = 0, distance = 0;
        if (at + 2 < size) {
            const size_t limit = size - at < kMaxMatch ? size - at : kMaxMatch;
            size_t candidate = head[hash(at)];
            for (size_t tries = 0; candidate && tries < kChain; ++tries) {
                const size_t from = candidate - 1;
                if (at - from > kWindow) break;
                size_t length = 0;
                while (length < limit && data[from + length] == data[at + length]) ++length;
                if (length > best) {
                    best = length;
                    distance = at - from;
                    if (length == limit) break;
                }
                candidate = previous[from % kWindow];
            }
        }
        if (best < 3) {
            writer.Symbol(data[at]);
            remember(at++);
            continue;
        }
        int code = 28;
        while (lengthBase[code] > best) --code;
        writer.Symbol(257 + code);
        writer.Put(static_cast<uint32_t>(best - lengthBase[code]), lengthExtra[code]);
        code = 29;
        while (distanceBase[code] > distance) --code;
        writer.Code(code, 5);
        writer.Put(static_cast<uint32_t>(distance - distanceBase[code]), distanceExtra[code]);
        for (const size_t end = at + best; at < end; ++at) remember(at);
    }
    writer.Symbol(256);
    writer.Flush();
    const uint32_t crc = Crc32(data, size), length = static_cast<uint32_t>(size);
    for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<uint8_t>(crc >> shift));
    for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<uint8_t>(length >> shift));
}

} // namespace GzipLogic
