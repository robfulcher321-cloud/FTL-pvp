#pragma once
// FTL PvP: what the handshake compares to decide "both players have the same
// mods" (0.10).
//
// Until 0.9.4 this was a CRC of the whole ftl.dat. That only works if patching
// the same mods gives the same *bytes* on every PC, which a mod manager does
// not promise (order of the files inside the package, compression). So the
// package is read instead: ftl.dat is FTL's "PKG" archive
//
//   "PKG\n", U16 header size (16), U16 entry size (20), U32 entries, U32 size of the path region   (all big-endian)
//   per entry: U32 path hash, U8 flags (bit 0: deflated), U24 offset of the path in the path region,
//              U32 data offset, U32 stored size, U32 unpacked size
//   the paths (zero-terminated), then the data
//
// (checked against the 1.6.9 ftl.dat: 3219 entries, none deflated, data
// starting right after the path region). What is compared:
//
//   * dataHash   every file under data/ (blueprints, events, layouts, Lua
//                scripts, hyperspace.xml: everything that decides how the game
//                plays) by path and unpacked content, independent of the order
//                and of how it is stored. Must be equal.
//   * otherHash  every other file (images, sounds, fonts) by path and unpacked
//                size only. A difference is reported and allowed: the host
//                runs the fight, so art can't change it.
//
// A file that isn't a PKG archive falls back to the CRC of the whole file.
//
// No FTL headers: tested outside the game (pvp/tests/datahash_test.sh).

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace pvp
{

struct DataHash
{
    uint8_t kind = 0;       // 0 unknown / unreadable, 1 whole-file CRC, 2 package contents
    uint64_t dataHash = 0;  // kind 1: the CRC32; kind 2: see above
    uint32_t dataFiles = 0; // kind 2: files under data/
    uint64_t otherHash = 0; // kind 2: everything else, by path and size
    uint32_t otherFiles = 0;
    uint64_t fileSize = 0;
    std::string problem;    // why it fell back / failed, for the log
};

// Works a slice at a time so a 1 GB ftl.dat doesn't stall the main menu.
class DataHasher
{
public:
    bool Open(const std::string &path);
    // Reads about `budgetBytes`; true when finished (Result() is final).
    bool Step(size_t budgetBytes);
    const DataHash &Result() const { return result; }

private:
    struct Entry { std::string path; uint32_t offset = 0, stored = 0, unpacked = 0; bool deflated = false; };
    bool ReadIndex();
    bool HashEntry(const Entry &e, uint32_t &crcOut);
    void StartWholeFile(const std::string &why);

    std::ifstream in;
    DataHash result;
    std::vector<Entry> dataEntries;
    size_t next = 0;
    bool whole = false, done = true;
    uint32_t wholeCrc = 0;
    std::vector<char> buf;
};

// One 64-bit value from a path and what is known of its content; summed over
// all files, so the order in the package doesn't matter.
uint64_t DataHashMix(const std::string &path, uint32_t contentCrc, uint32_t size);

} // namespace pvp
