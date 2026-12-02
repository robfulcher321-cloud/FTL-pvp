// FTL PvP: content hash of ftl.dat for the handshake. See PvpDataHash.h.

#include "PvpDataHash.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <zlib.h>

namespace pvp
{

uint32_t Crc32Update(uint32_t crc, const char *data, size_t len); // PvpSession.cpp

namespace
{
    uint32_t Be32(const unsigned char *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
    uint16_t Be16(const unsigned char *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }

    // The game finds files without caring about case or the kind of slash.
    std::string NormalPath(std::string s)
    {
        for (char &c : s)
        {
            if (c == '\\') c = '/';
            else c = (char)std::tolower((unsigned char)c);
        }
        return s;
    }

    bool Inflate(const std::vector<char> &in, std::vector<char> &out, uint32_t expect)
    {
        // zlib-wrapped first (what a PKG writer normally produces), then raw.
        for (int windowBits : { 15 + 32, -15 })
        {
            z_stream z;
            std::memset(&z, 0, sizeof(z));
            if (inflateInit2(&z, windowBits) != Z_OK) return false;
            out.assign(expect ? expect : 1, 0);
            z.next_in = (Bytef *)in.data();
            z.avail_in = (uInt)in.size();
            z.next_out = (Bytef *)out.data();
            z.avail_out = (uInt)out.size();
            int r = inflate(&z, Z_FINISH);
            uLong got = z.total_out;
            inflateEnd(&z);
            if (r == Z_STREAM_END && got == expect) return true;
        }
        return false;
    }
}

uint64_t DataHashMix(const std::string &path, uint32_t contentCrc, uint32_t size)
{
    // FNV-1a over the path, then the content's CRC and size, then a final
    // scramble (splitmix64) so that sums of these don't cancel in patterns.
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : path) { h ^= c; h *= 1099511628211ull; }
    for (int i = 0; i < 4; ++i) { h ^= (uint8_t)(contentCrc >> (8 * i)); h *= 1099511628211ull; }
    for (int i = 0; i < 4; ++i) { h ^= (uint8_t)(size >> (8 * i)); h *= 1099511628211ull; }
    h += 0x9e3779b97f4a7c15ull;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebull;
    return h ^ (h >> 31);
}

void DataHasher::StartWholeFile(const std::string &why)
{
    result = DataHash();
    result.problem = why;
    in.clear();
    in.seekg(0, std::ios::end);
    result.fileSize = (uint64_t)std::max<std::streamoff>(0, in.tellg());
    in.seekg(0);
    whole = true;
    wholeCrc = 0xFFFFFFFFu;
    dataEntries.clear();
    next = 0;
}

bool DataHasher::ReadIndex()
{
    unsigned char head[16];
    in.seekg(0, std::ios::end);
    uint64_t size = (uint64_t)std::max<std::streamoff>(0, in.tellg());
    in.seekg(0);
    in.read((char *)head, sizeof(head));
    if (!in || std::memcmp(head, "PKG\n", 4) != 0) { StartWholeFile("not a PKG archive"); return false; }
    uint32_t headerSize = Be16(head + 4), entrySize = Be16(head + 6), count = Be32(head + 8), pathBytes = Be32(head + 12);
    if (headerSize < 16 || entrySize < 20 || count > 2000000 || (uint64_t)headerSize + (uint64_t)count * entrySize + pathBytes > size)
    {
        StartWholeFile("PKG index doesn't fit the file");
        return false;
    }
    std::vector<unsigned char> index((size_t)count * entrySize);
    std::vector<char> paths(pathBytes);
    in.seekg(headerSize);
    if (count) in.read((char *)index.data(), (std::streamsize)index.size());
    if (pathBytes) in.read(paths.data(), (std::streamsize)paths.size());
    if (!in) { StartWholeFile("PKG index unreadable"); return false; }

    result = DataHash();
    result.kind = 2;
    result.fileSize = size;
    for (uint32_t i = 0; i < count; ++i)
    {
        const unsigned char *e = index.data() + (size_t)i * entrySize;
        uint32_t flagsAndPath = Be32(e + 4);
        uint32_t pathOff = flagsAndPath & 0x00ffffffu;
        Entry en;
        en.deflated = ((flagsAndPath >> 24) & 1) != 0;
        en.offset = Be32(e + 8);
        en.stored = Be32(e + 12);
        en.unpacked = Be32(e + 16);
        if (pathOff >= pathBytes || (uint64_t)en.offset + en.stored > size) { StartWholeFile("PKG entry " + std::to_string(i) + " points outside the file"); return false; }
        size_t end = pathOff;
        while (end < pathBytes && paths[end] != 0) ++end;
        en.path = NormalPath(std::string(paths.data() + pathOff, end - pathOff));
        if (en.path.compare(0, 5, "data/") == 0) dataEntries.push_back(en);
        else
        {
            result.otherHash += DataHashMix(en.path, 0, en.unpacked);
            ++result.otherFiles;
        }
    }
    result.dataFiles = (uint32_t)dataEntries.size();
    if (dataEntries.empty()) { StartWholeFile("PKG archive has no data/ files"); return false; }
    return true;
}

bool DataHasher::Open(const std::string &path)
{
    in.close();
    in.clear();
    in.open(path, std::ios::binary);
    result = DataHash();
    dataEntries.clear();
    next = 0;
    whole = false;
    done = false;
    if (!in) { result.problem = "can't open " + path; done = true; return false; }
    ReadIndex();
    return true;
}

bool DataHasher::HashEntry(const Entry &e, uint32_t &crcOut)
{
    buf.resize(e.stored);
    in.clear();
    in.seekg(e.offset);
    if (e.stored) in.read(buf.data(), (std::streamsize)e.stored);
    if (!in) return false;
    if (e.deflated)
    {
        std::vector<char> plain;
        if (!Inflate(buf, plain, e.unpacked)) return false;
        crcOut = Crc32Update(0xFFFFFFFFu, plain.data(), plain.size()) ^ 0xFFFFFFFFu;
    }
    else crcOut = Crc32Update(0xFFFFFFFFu, buf.data(), buf.size()) ^ 0xFFFFFFFFu;
    return true;
}

bool DataHasher::Step(size_t budgetBytes)
{
    if (done) return true;
    size_t spent = 0;
    if (!whole)
    {
        while (next < dataEntries.size() && spent < budgetBytes)
        {
            const Entry &e = dataEntries[next];
            uint32_t crc = 0;
            if (!HashEntry(e, crc))
            {
                StartWholeFile("can't read " + e.path + " from the package");
                break;
            }
            result.dataHash += DataHashMix(e.path, crc, e.unpacked);
            spent += e.stored + 64;
            ++next;
        }
        if (!whole)
        {
            if (next < dataEntries.size()) return false;
            done = true;
            in.close();
            buf.clear();
            buf.shrink_to_fit();
            return true;
        }
    }
    // Whole file (fallback).
    buf.resize(1 << 20);
    while (spent < budgetBytes)
    {
        in.read(buf.data(), (std::streamsize)buf.size());
        std::streamsize n = in.gcount();
        if (n > 0) wholeCrc = Crc32Update(wholeCrc, buf.data(), (size_t)n);
        spent += (size_t)std::max<std::streamsize>(n, 1);
        if (!in)
        {
            result.kind = result.fileSize > 0 ? 1 : 0;
            result.dataHash = wholeCrc ^ 0xFFFFFFFFu;
            done = true;
            in.close();
            buf.clear();
            buf.shrink_to_fit();
            return true;
        }
    }
    return false;
}

} // namespace pvp
