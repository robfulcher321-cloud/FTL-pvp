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
static const uint16_t PROTOCOL_VERSION = 28; // 28: a ship's snapshot carries its crew's names and looks; 27: the shop's reroll (ShopStock carries the rerolls, LobbyReroll)
static const char *const PVP_MOD_VERSION = "0.15.1";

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
    // 9 and 10 were the 0.5 "each side owns its ship" messages (retired).
    Fire = 9,
    ShipState = 10,

    // Host-authoritative fight (0.6+): the host runs the real fight for both
    // ships; the guest sends its player's actions and shows the host's result.
    Intent = 11,     // state:   guest -> host: its starting state (roster, power, weapon power, doors, drones), until the host has it
    WeaponCmd = 12,  // command: guest -> host: weapon N aimed at points / aim cleared
    World = 13,      // state:   host -> guest: both ships' state, stamped with host time
    Shot = 14,       // command: host -> guest: weapon N of ship S fired projectile #id at points
    ShotResult = 15, // command: host -> guest: projectile #id hit or missed (dodged), at host time T
    Loadout = 16,    // command: both ways at fight start: my weapons per slot + reactor

    // Frame stream (0.7+): the guest replays the host's fight frame by frame.
    // 13-15 (World / Shot / ShotResult) are retired.
    Frame = 17,      // state:   host -> guest: one host frame = events that happened in it + both ships' state + projectiles
    CrewOrder = 18,  // command: guest -> host: crew member N was ordered to room R (slot S)
    SysCmd = 19,     // command: guest -> host: one press / click with a sequence number: teleport, mind control, hacking, crew ability, time dilation,
                     //          and (0.9) system power, weapon power / autofire, drone, door, cloak, battery
    Timing = 20,     // state:   guest -> host, once a second: its jitter buffer (ms) and the jitter it measured (ms)
    Resume = 21,     // command: both ways after a reconnect in the middle of a fight: which fight, and (guest) the last host frame it has

    // The lobby before a fight (0.11, PvpLobby.cpp). Kept per player id and per round, so more than two players fit later.
    LobbyPlayer = 22,   // command: one player's record: id, name, ship, stage, ready, round, its ship as the run began and as it is now,
                        //          and the host's verdict on it. A player sends its own; the host sends everyone's (with its verdict) to everyone.
    LobbySettings = 23, // command: host -> all: the receiver's player id, lobby on / off, round, starting scrap, stock mode, stock seed
    ShopStock = 24,     // command: host -> a player: the round's stock for that player (weapons, drones, augments, crew with prices; missiles, drone parts)
    LobbyGo = 25,       // command: host -> all: everyone is ready and checked: the round's fights start; the list of pairings
    LobbyReroll = 26,   // command: a player -> host (organised games): a new random stock for my shop this round (it pays the fee)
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
    void Fail() { ok = false; }
    size_t Left() const { return pos <= data.size() ? data.size() - pos : 0; }

private:
    uint64_t Take(int bytes);
    const std::vector<uint8_t> &data;
    size_t pos;
    bool ok;
};

// Byte-level delta between two buffers of the same stream (used for Frame:
// most of a frame repeats the previous one). Format: U32 new length, then
// runs of [U16 bytes unchanged][U16 bytes that follow, changed]. Positions
// past the end of `prev` count as changed. The transport is ordered and
// reliable, so "previous" is always the frame the other side just decoded.
std::vector<uint8_t> DeltaEncode(const std::vector<uint8_t> &prev, const std::vector<uint8_t> &cur);
bool DeltaDecode(const std::vector<uint8_t> &prev, const uint8_t *delta, size_t deltaLen, std::vector<uint8_t> &out);

// Handshake payload, shared by both sides.
struct HelloInfo
{
    uint32_t magic = PROTOCOL_MAGIC;
    uint16_t protocolVersion = PROTOCOL_VERSION;
    std::string pvpVersion = PVP_MOD_VERSION;
    std::string hyperspaceVersion;
    // What is installed (0.10, see PvpDataHash.h): the files under data/ by
    // content, everything else by path and size.
    uint8_t dataKind = 0;      // 0 unknown, 1 CRC of the whole ftl.dat, 2 contents of the package
    uint64_t dataHash = 0;
    uint32_t dataFiles = 0;
    uint64_t otherHash = 0;
    uint64_t dataSize = 0;     // size of ftl.dat (only compared for kind 1)
    // Reconnecting in the middle of a fight (0.10): the part we had in it
    // (0 none, 1 host, 2 guest) and the fight's number. When both sides name
    // the same fight and opposite parts, they keep those parts whichever of
    // them happened to connect / listen this time.
    uint8_t resumeRole = 0;
    uint32_t resumeFight = 0;
    // A fight inside an organised game (0.14, protocol 26; PvpOrganiser.h):
    // the game's number and this player's id in it + 1 (0 = not in one), so
    // a fight link only ever joins the two players the organiser paired.
    uint32_t orgGame = 0;
    uint8_t orgPlayer = 0;
};

std::vector<uint8_t> EncodeHello(const HelloInfo &h);
bool DecodeHello(Reader &r, HelloInfo &out);

// Returns an empty string when compatible, otherwise a human-readable reason.
std::string CheckCompatible(const HelloInfo &mine, const HelloInfo &theirs);
// Compatible, but worth telling the players (art / sound files differ). Empty when there is nothing to say.
std::string CompatibilityNote(const HelloInfo &mine, const HelloInfo &theirs);

} // namespace pvp
