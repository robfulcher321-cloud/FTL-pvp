#include "PvpProtocol.h"

#include <cstdio>

namespace pvp
{

Delivery DeliveryOf(MsgType t)
{
    switch (t)
    {
    case MsgType::Ping:
    case MsgType::Pong:
    case MsgType::ShipState:
    case MsgType::Intent:
    case MsgType::World:
    case MsgType::Frame:
    case MsgType::Timing:
        return Delivery::State;
    default:
        return Delivery::Command;
    }
}

const char *NameOf(MsgType t)
{
    switch (t)
    {
    case MsgType::Hello: return "Hello";
    case MsgType::HelloResult: return "HelloResult";
    case MsgType::Ping: return "Ping";
    case MsgType::Pong: return "Pong";
    case MsgType::Text: return "Text";
    case MsgType::Bye: return "Bye";
    case MsgType::ArenaShip: return "ArenaShip";
    case MsgType::ArenaLeave: return "ArenaLeave";
    case MsgType::Fire: return "Fire";
    case MsgType::ShipState: return "ShipState";
    case MsgType::Intent: return "Intent";
    case MsgType::WeaponCmd: return "WeaponCmd";
    case MsgType::World: return "World";
    case MsgType::Shot: return "Shot";
    case MsgType::ShotResult: return "ShotResult";
    case MsgType::Loadout: return "Loadout";
    case MsgType::Frame: return "Frame";
    case MsgType::CrewOrder: return "CrewOrder";
    case MsgType::SysCmd: return "SysCmd";
    case MsgType::Timing: return "Timing";
    case MsgType::Resume: return "Resume";
    case MsgType::LobbyPlayer: return "LobbyPlayer";
    case MsgType::LobbySettings: return "LobbySettings";
    case MsgType::ShopStock: return "ShopStock";
    case MsgType::LobbyGo: return "LobbyGo";
    case MsgType::LobbyReroll: return "LobbyReroll";
    }
    return "Unknown";
}

std::vector<uint8_t> DeltaEncode(const std::vector<uint8_t> &prev, const std::vector<uint8_t> &cur)
{
    std::vector<uint8_t> out;
    uint32_t n = (uint32_t)cur.size();
    for (int i = 0; i < 4; ++i) out.push_back((uint8_t)(n >> (8 * i)));
    size_t pos = 0;
    while (pos < cur.size())
    {
        size_t same = 0;
        while (pos + same < cur.size() && pos + same < prev.size() && cur[pos + same] == prev[pos + same] && same < 65535) ++same;
        size_t start = pos + same, diff = 0;
        // A changed run ends at 4 unchanged bytes in a row (a shorter gap
        // costs less inside the run than a new run header).
        while (start + diff < cur.size() && diff < 65535)
        {
            size_t q = start + diff, eq = 0;
            while (eq < 4 && q + eq < cur.size() && q + eq < prev.size() && cur[q + eq] == prev[q + eq]) ++eq;
            if (eq == 4) break;
            ++diff;
        }
        out.push_back((uint8_t)same); out.push_back((uint8_t)(same >> 8));
        out.push_back((uint8_t)diff); out.push_back((uint8_t)(diff >> 8));
        out.insert(out.end(), cur.begin() + start, cur.begin() + start + diff);
        pos = start + diff;
    }
    return out;
}

bool DeltaDecode(const std::vector<uint8_t> &prev, const uint8_t *delta, size_t deltaLen, std::vector<uint8_t> &out)
{
    out.clear();
    if (deltaLen < 4) return false;
    uint32_t n = 0;
    for (int i = 0; i < 4; ++i) n |= (uint32_t)delta[i] << (8 * i);
    if (n > (1u << 20)) return false;
    size_t p = 4;
    out.reserve(n);
    while (out.size() < n)
    {
        if (p + 4 > deltaLen) return false;
        size_t same = delta[p] | (delta[p + 1] << 8), diff = delta[p + 2] | (delta[p + 3] << 8);
        p += 4;
        if (out.size() + same > prev.size() || out.size() + same + diff > n || p + diff > deltaLen) return false;
        if (same == 0 && diff == 0) return false;
        out.insert(out.end(), prev.begin() + out.size(), prev.begin() + out.size() + same);
        out.insert(out.end(), delta + p, delta + p + diff);
        p += diff;
    }
    return p == deltaLen;
}

uint64_t Reader::Take(int bytes)
{
    if (!ok || pos + bytes > data.size())
    {
        ok = false;
        return 0;
    }
    uint64_t v = 0;
    for (int i = 0; i < bytes; ++i) v |= (uint64_t)data[pos + i] << (8 * i);
    pos += bytes;
    return v;
}

std::string Reader::Str()
{
    uint32_t len = U32();
    if (!ok || pos + len > data.size())
    {
        ok = false;
        return std::string();
    }
    std::string s((const char *)data.data() + pos, len);
    pos += len;
    return s;
}

std::vector<uint8_t> EncodeHello(const HelloInfo &h)
{
    Writer w(MsgType::Hello);
    w.U32(h.magic).U16(h.protocolVersion).Str(h.pvpVersion).Str(h.hyperspaceVersion).U8(h.dataKind).U64(h.dataHash).U32(h.dataFiles).U64(h.otherHash).U64(h.dataSize).U8(h.resumeRole).U32(h.resumeFight).U32(h.orgGame).U8(h.orgPlayer);
    return w.Data();
}

bool DecodeHello(Reader &r, HelloInfo &out)
{
    out.magic = r.U32();
    out.protocolVersion = r.U16();
    out.pvpVersion = r.Str();
    out.hyperspaceVersion = r.Str();
    out.dataKind = r.U8();
    out.dataHash = r.U64();
    out.dataFiles = r.U32();
    out.otherHash = r.U64();
    out.dataSize = r.U64();
    out.resumeRole = r.U8();
    out.resumeFight = r.U32();
    out.orgGame = r.U32();
    out.orgPlayer = r.U8();
    return r.Ok();
}

static std::string Hex(uint64_t v)
{
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llX", (unsigned long long)v);
    return buf;
}

std::string CheckCompatible(const HelloInfo &mine, const HelloInfo &theirs)
{
    if (theirs.magic != PROTOCOL_MAGIC) return "the other program is not FTL PvP";
    if (theirs.protocolVersion != mine.protocolVersion)
        return "PvP protocol mismatch (you " + std::to_string(mine.protocolVersion) + ", them " + std::to_string(theirs.protocolVersion) + ") - both players need the same PvP build";
    if (theirs.pvpVersion != mine.pvpVersion)
        return "PvP version mismatch (you " + mine.pvpVersion + ", them " + theirs.pvpVersion + ")";
    if (theirs.hyperspaceVersion != mine.hyperspaceVersion)
        return "Hyperspace version mismatch (you " + mine.hyperspaceVersion + ", them " + theirs.hyperspaceVersion + ")";
    if (mine.dataKind == 0 || theirs.dataKind == 0)
        return "could not verify game data (ftl.dat unreadable on one side)";
    if (mine.dataKind != theirs.dataKind)
        return "game data can't be compared (one ftl.dat is a normal package, the other isn't) - both players need the same install";
    if (mine.dataKind == 1 && (theirs.dataHash != mine.dataHash || theirs.dataSize != mine.dataSize))
        return "installed mods differ (ftl.dat " + Hex(mine.dataHash) + " vs " + Hex(theirs.dataHash) + ") - both players need identical mods";
    if (mine.dataKind == 2 && (theirs.dataHash != mine.dataHash || theirs.dataFiles != mine.dataFiles))
        return "installed mods differ (game data " + Hex(mine.dataHash) + " / " + std::to_string(mine.dataFiles) + " files vs " + Hex(theirs.dataHash) + " / " +
               std::to_string(theirs.dataFiles) + ") - both players need the same mods in the same order";
    if (mine.orgGame != theirs.orgGame)
        return mine.orgGame && theirs.orgGame ? "the other player is in a different game" : "one of the two players is in an organised game and the other is not";
    return std::string();
}

std::string CompatibilityNote(const HelloInfo &mine, const HelloInfo &theirs)
{
    if (mine.dataKind == 2 && theirs.dataKind == 2 && mine.otherHash != theirs.otherHash)
        return "images / sounds differ between the two installs (" + Hex(mine.otherHash) + " vs " + Hex(theirs.otherHash) + "): the game data is the same, so the fight is; it may look or sound different";
    return std::string();
}

} // namespace pvp
