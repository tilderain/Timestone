// Writes UMVC3Hook/code/chardata_stock.h from an unmodded install:
//   gcc -O2 tools/gen_chardata_stock.c -lz -o /tmp/gen
//   /tmp/gen <game>/nativePCx64/chr/archive > UMVC3Hook/code/chardata_stock.h
// The value is chardata_check.cpp's: FNV-1a 64 over the gameplay files of
// NNNN_param.arc, NNNN_cmn.arc and a costume archive (name, type, unpacked
// size, the Adler-32 its zlib stream ends with), in the order of the names.
// Checks on the way that a stock costume archive holds no gameplay file (so
// one value does for every colour) and that the four bytes are the Adler-32.
// With a third argument, a costume archive: prints character <id>'s value
// with that archive as its colour's (to try a mod):
//   /tmp/gen <archive folder> <id> <costume.arc>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static const uint32_t kTypes[] = {0x5A7E5D8A, 0x227A8048, 0x5B486CCE, 0x3C6EA504, 0x52A8DBF6, 0x28DD8317,
                                  0x3C41466B, 0x1DF3E03E, 0x05500206, 0x10BE43D4, 0x141D851F, 0x76820D81};
typedef struct { char name[65]; uint32_t type, unpacked; unsigned char sum[4]; } Entry;
static Entry g_entries[8192];
static int g_count;

static uint64_t fnv(uint64_t h, const void* data, size_t n)
{
    const unsigned char* p = data;
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 0x100000001B3ULL; }
    return h;
}
static int order(const void* a, const void* b)
{
    const Entry* x = a; const Entry* y = b;
    int c = strcmp(x->name, y->name);
    if (c) return c;
    if (x->type != y->type) return x->type < y->type ? -1 : 1;
    return memcmp(x->sum, y->sum, 4);
}
// The gameplay files of an archive, added to g_entries. -1: unreadable; else how many.
static int list(const char* path, int verify)
{
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); size_t size = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char* arc = malloc(size);
    if (fread(arc, 1, size, f) != size || memcmp(arc, "ARC\0", 4)) { fclose(f); free(arc); return -1; }
    fclose(f);
    uint16_t n; memcpy(&n, arc + 6, 2);
    int added = 0;
    for (int i = 0; i < n; ++i) {
        const unsigned char* r = arc + 8 + i * 80;
        uint32_t x[4]; memcpy(x, r + 64, 16);
        int wanted = 0;
        for (size_t t = 0; t < sizeof(kTypes) / sizeof(kTypes[0]); ++t) wanted |= kTypes[t] == x[0];
        char name[65] = {0}; memcpy(name, r, 64);
        if (!wanted || strncmp(name, "chr\\", 4) || strstr(name, "\\effect\\") || strstr(name, "\\weapon\\")) continue;
        Entry* e = &g_entries[g_count++];
        memset(e, 0, sizeof(*e));
        strcpy(e->name, name); e->type = x[0]; e->unpacked = x[2] & 0x1FFFFFFF;
        memcpy(e->sum, arc + x[3] + x[1] - 4, 4);
        ++added;
        if (verify) {
            uLongf got = e->unpacked;
            unsigned char* data = malloc(got ? got : 1);
            if (uncompress(data, &got, arc + x[3], x[1]) != Z_OK || got != e->unpacked) { fprintf(stderr, "bad %s in %s\n", name, path); exit(1); }
            uLong adler = adler32(adler32(0, 0, 0), data, got);
            unsigned char want[4] = {adler >> 24, adler >> 16, adler >> 8, adler};
            if (memcmp(want, e->sum, 4)) { fprintf(stderr, "no Adler-32 at the end of %s in %s\n", name, path); exit(1); }
            free(data);
        }
    }
    free(arc);
    return added;
}
static uint64_t value(void)
{
    if (!g_count) return 0;
    qsort(g_entries, g_count, sizeof(Entry), order);
    uint64_t h = 0xCBF29CE484222325ULL;
    for (int i = 0; i < g_count; ++i) {
        h = fnv(h, g_entries[i].name, strlen(g_entries[i].name));
        h = fnv(h, &g_entries[i].type, 4);
        h = fnv(h, &g_entries[i].unpacked, 4);
        h = fnv(h, g_entries[i].sum, 4);
    }
    return h;
}

int main(int argc, char** argv)
{
    if (argc < 2) return 1;
    char path[1024];
    if (argc == 4) {
        int id = atoi(argv[2]);
        g_count = 0;
        snprintf(path, sizeof(path), "%s/%04d_param.arc", argv[1], id); int a = list(path, 1);
        snprintf(path, sizeof(path), "%s/%04d_cmn.arc", argv[1], id); int b = list(path, 1);
        int c = list(argv[3], 1);
        printf("character %d: %d + %d + %d gameplay files, value %016llX\n", id, a, b, c, (unsigned long long)value());
        return 0;
    }
    enum { count = 52 };
    printf("// One value a stock character (Steam release), by character id; 0 where\n"
           "// there is none, and at 0 the files all characters share: chardata_check.cpp's value of its gameplay files, which is\n"
           "// the same for every colour (a stock costume archive holds none). Written\n"
           "// by tools/gen_chardata_stock.c from an unmodded install.\n#pragma once\n#include <cstdint>\n\n"
           "constexpr int kStockParamCount = %d;\n"
           "constexpr uint64_t kStockParamHash[kStockParamCount] = {\n", count);
    for (int id = 0; id < count; ++id) {
        g_count = 0;
        snprintf(path, sizeof(path), "%s/%04d_param.arc", argv[1], id); int a = list(path, 1);
        snprintf(path, sizeof(path), "%s/%04d_cmn.arc", argv[1], id); int b = list(path, 1);
        if (id == 0) { // what all characters share
            snprintf(path, sizeof(path), "%s/0000_00.arc", argv[1]);
            int c = list(path, 1);
            fprintf(stderr, "0: %d in 0000_00.arc\n", c);
            printf("    0x%016llXULL, // 0: the common files\n", (unsigned long long)(c > 0 ? value() : 0));
            continue;
        }
        uint64_t h = a > 0 && b >= 0 ? value() : 0;
        int costumes = 0;
        for (int color = 0; color < 100 && a > 0; ++color) {
            g_count = 0;
            snprintf(path, sizeof(path), "%s/%04d_%02d.arc", argv[1], id, color);
            int c = list(path, 0);
            if (c > 0) { fprintf(stderr, "%s holds %d gameplay files: not stock?\n", path, c); return 1; }
            costumes += c == 0;
        }
        if (a > 0) fprintf(stderr, "%d: %d in param, %d in cmn, %d costume archives with none\n", id, a, b, costumes);
        printf("    0x%016llXULL, // %d\n", (unsigned long long)h, id);
    }
    printf("};\n");
    return 0;
}
