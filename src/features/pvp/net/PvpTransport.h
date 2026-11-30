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

    // Listen for one incoming peer on all interfaces.
    bool Listen(uint16_t port);

    // Drive connects/accepts, send queued data, read incoming frames.
    void Poll();

    // Queue one frame (length prefix is added here).
    void SendFrame(const std::vector<uint8_t> &frame);

    // Take the next complete incoming frame. Returns false when none is waiting.
    bool PopFrame(std::vector<uint8_t> &out);

    void Close();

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

    intptr_t listenSock;
    intptr_t sock;
    State state;
    std::string lastError;
    std::string peerAddress;

    std::vector<uint8_t> sendBuf;
    std::vector<uint8_t> recvBuf;
    std::deque<std::vector<uint8_t>> inbox;
};

// Milliseconds from a steady clock, for timeouts and ping.
uint64_t NowMs();

} // namespace pvp
