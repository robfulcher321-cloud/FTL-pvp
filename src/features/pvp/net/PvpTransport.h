#pragma once

// PvP transport layer: one TCP connection between two FTL instances.
//
// Deliberately knows nothing about FTL or the game. Everything above this
// (protocol, session, game hooks) talks to it through byte frames only, so the
// connection type can later change (UDP, relay server for internet play)
// without touching game code.
//
// Non-blocking: call Poll() once per frame from the main thread.

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace pvp
{

class Transport
{
public:
    enum class State
    {
        Idle,
        Connecting,
        Listening,
        Connected,
        Failed,
    };

    Transport();
    ~Transport();
    Transport(const Transport &) = delete;
    Transport &operator=(const Transport &) = delete;

    // Start a non-blocking connect. Result shows up in State() after Poll().
    bool Connect(const std::string &ip, uint16_t port);

    // Internet play without port forwarding, two ways (0.9.3):
    //
    // Relay: both players connect OUT to a small relay server (pvp/relay) and
    // name the same room; the relay pairs them and from then on copies bytes
    // between the two connections. The first one in the room is the host.
    bool ConnectRelay(const std::string &host, uint16_t port, const std::string &room);

    // Steam: packets go through Steam's own peer-to-peer networking
    // (ISteamNetworking, from the steam_api.dll FTL already loads; Steam
    // punches through routers or relays by itself). `peer` is the other
    // player's 17-digit Steam ID or their Steam friend name. Both players do
    // the same; the lower Steam ID is the host.
    bool ConnectSteam(const std::string &peer);

    // 0 = decided by who connected / listened (plain TCP); 1 = we are the
    // host, 2 = we are the guest (relay, Steam).
    int Role() const { return role; }
    // Relay / Steam: what we are waiting for, for the status line.
    const std::string &WaitingFor() const { return waitingFor; }
    // Our own Steam ID and name ("" when Steam isn't there), to tell the opponent.
    static std::string SteamSelf();

    // Listen for one incoming peer on all interfaces.
    bool Listen(uint16_t port);

    // Drive connects/accepts, send queued data, read incoming frames.
    void Poll();

    // Queue one frame (length prefix is added here).
    void SendFrame(const std::vector<uint8_t> &frame);

    // Take the next complete incoming frame. Returns false when none is waiting.
    bool PopFrame(std::vector<uint8_t> &out);

    void Close();
    // Bytes queued by SendFrame that the connection hasn't taken yet (a
    // stalled line shows up here first).
    size_t PendingBytes() const { return sendBuf.size(); }

    State GetState() const { return state; }
    const std::string &LastError() const { return lastError; }
    const std::string &PeerAddress() const { return peerAddress; }

    // Largest frame accepted from the peer. Anything bigger is treated as a
    // corrupt or hostile stream and drops the connection.
    static const uint32_t MAX_FRAME_BYTES = 4 * 1024 * 1024;

private:
    void Fail(const std::string &why);
    void PollConnecting();
    void PollListening();
    void PollConnected();
    void SplitFrames();
    void OnConnected();
    void PollRelayHello();
    void PollSteam();

    intptr_t listenSock;
    intptr_t sock;
    State state;
    std::string lastError;
    std::string peerAddress;

    std::vector<uint8_t> sendBuf;
    std::vector<uint8_t> recvBuf;
    std::deque<std::vector<uint8_t>> inbox;

    int role = 0;
    std::string waitingFor;
    int relayStage = 0;        // 0 not a relay link, 1 connecting to the relay, 2 waiting for the other player
    std::string relayRoom, relayLine;
    bool steam = false;
    uint64_t steamPeer = 0, steamLastKnock = 0;
};

// Milliseconds from a steady clock, for timeouts and ping.
uint64_t NowMs();

} // namespace pvp
