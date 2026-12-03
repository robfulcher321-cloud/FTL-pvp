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

    // Take over a connection a Listener accepted (0.14: the organiser's links).
    bool Adopt(intptr_t acceptedSocket, const std::string &peer);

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

// Accepts any number of connections on a port (0.14: an organised game has a
// link to every player). Each accepted one becomes a Transport via Adopt.
class Listener
{
public:
    Listener();
    ~Listener();
    Listener(const Listener &) = delete;
    Listener &operator=(const Listener &) = delete;
    bool Listen(uint16_t port);
    // The next waiting connection: its socket (for Transport::Adopt) and who it is. False when none.
    bool Accept(intptr_t &sock, std::string &peer);
    void Close();
    bool IsOpen() const;
    uint16_t Port() const { return port; }
    const std::string &LastError() const { return lastError; }

private:
    intptr_t sock;
    uint16_t port = 0;
    std::string lastError;
};

// One UDP socket for finding games on the local network (0.14, PvpOrganiser.cpp).
// Non-blocking. A game's host binds the lobby port and answers; a player
// looking for games sends from any port to the broadcast addresses.
class UdpSocket
{
public:
    UdpSocket();
    ~UdpSocket();
    UdpSocket(const UdpSocket &) = delete;
    UdpSocket &operator=(const UdpSocket &) = delete;
    // port 0 = any free port. bindIp "" = every interface. The port can be shared (several hosts on one PC).
    bool Open(uint16_t port, const std::string &bindIp = std::string());
    bool SendTo(const std::string &ip, uint16_t port, const std::vector<uint8_t> &data);
    bool Recv(std::vector<uint8_t> &data, std::string &fromIp, uint16_t &fromPort);
    void Close();
    bool IsOpen() const;
    const std::string &LastError() const { return lastError; }
    // This PC's own IPv4 addresses (not 127.0.0.1): one per network it is on,
    // a ZeroTier / Radmin network included.
    static std::vector<std::string> LocalAddresses();

private:
    intptr_t sock;
    std::string lastError;
};

// Milliseconds from a steady clock, for timeouts and ping.
uint64_t NowMs();

} // namespace pvp
