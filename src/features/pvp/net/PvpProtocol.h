#pragma once

// PvP wire protocol: message types and a small little-endian encoder/decoder.
//
// Rules that keep this stable as the mod grows:
//  * Every message starts with a 1-byte MsgType. Never reuse or renumber a type;
//    add new ones at the end.
//  * PROTOCOL_VERSION goes up whenever any message layout changes. The
//    handshake refuses mismatched versions, so old and new builds never try to
//    read each other's messages.
//  * Two delivery kinds (see DESIGN.md): "command" messages must arrive in
//    order and are never dropped; "state" messages only need the newest copy.
//    Both ride on TCP for now; the split is recorded per type so a later UDP
//    transport knows which is which.

#include <cstdint>
#include <string>
#include <vector>

namespace pvp
{

static const uint32_t PROTOCOL_MAGIC = 0x50565046; // "FPVP"
static const uint16_t PROTOCOL_VERSION = 5;
static const char *const PVP_MOD_VERSION = "0.5.0";

enum class MsgType : uint8_t
{
    Hello = 1,       // command: identity + version + data checksum
    HelloResult = 2, // command: handshake accepted / rejected (+ reason)
    Ping = 3,        // state:   latency probe
    Pong = 4,        // state:   latency reply
    Text = 5,        // command: free text, for testing the link
    Bye = 6,         // command: clean disconnect (+ reason)
    ArenaShip = 7,   // command: I started an arena run with this ship (blueprint id)
    ArenaLeave = 8,  // command: I left the arena (back to menu / run ended)

    // ---- Game messages (9+). The session only routes these; PvpArena.cpp
    // encodes/decodes them. See pvp/DESIGN.md "ownership rule".
    Fire = 9,        // command: I fired weapon W (shot #, expected flight ms) at rooms R(+offsets) of YOUR ship - you resolve it
    ShipState = 10,  // state:   my real ship's state (hull, ...) for your puppet copy
};

static const uint8_t FIRST_GAME_MSG = 9;

enum class Delivery { Command, State };
Delivery DeliveryOf(MsgType t);
const char *NameOf(MsgType t);

class Writer
{
public:
    explicit Writer(MsgType t) { U8((uint8_t)t); }
    Writer &U8(uint8_t v) { buf.push_back(v); return *this; }
    Writer &U16(uint16_t v) { for (int i = 0; i < 2; ++i) buf.push_back((uint8_t)(v >> (8 * i))); return *this; }
    Writer &U32(uint32_t v) { for (int i = 0; i < 4; ++i) buf.push_back((uint8_t)(v >> (8 * i))); return *this; }
    Writer &U64(uint64_t v) { for (int i = 0; i < 8; ++i) buf.push_back((uint8_t)(v >> (8 * i))); return *this; }
    Writer &I32(int32_t v) { return U32((uint32_t)v); }
    Writer &Str(const std::string &s)
    {
        U32((uint32_t)s.size());
        buf.insert(buf.end(), s.begin(), s.end());
        return *this;
    }
    const std::vector<uint8_t> &Data() const { return buf; }

private:
    std::vector<uint8_t> buf;
};

// Reads fields in order. Any read past the end sets ok=false and returns zeros,
// so callers check ok once at the end instead of after every field.
class Reader
{
public:
    explicit Reader(const std::vector<uint8_t> &d) : data(d), pos(0), ok(!d.empty()) {}
    MsgType Type() { return (MsgType)U8(); }
    uint8_t U8() { return (uint8_t)Take(1); }
    uint16_t U16() { return (uint16_t)Take(2); }
    uint32_t U32() { return (uint32_t)Take(4); }
    uint64_t U64() { return Take(8); }
    int32_t I32() { return (int32_t)U32(); }
    std::string Str();
    bool Ok() const { return ok; }

private:
    uint64_t Take(int bytes);
    const std::vector<uint8_t> &data;
    size_t pos;
    bool ok;
};

// Handshake payload, shared by both sides.
struct HelloInfo
{
    uint32_t magic = PROTOCOL_MAGIC;
    uint16_t protocolVersion = PROTOCOL_VERSION;
    std::string pvpVersion = PVP_MOD_VERSION;
    std::string hyperspaceVersion;
    uint32_t dataChecksum = 0; // CRC32 of ftl.dat (all mod content); 0 = unknown
    uint64_t dataSize = 0;
};

std::vector<uint8_t> EncodeHello(const HelloInfo &h);
bool DecodeHello(Reader &r, HelloInfo &out);

// Returns an empty string when compatible, otherwise a human-readable reason.
std::string CheckCompatible(const HelloInfo &mine, const HelloInfo &theirs);

} // namespace pvp
