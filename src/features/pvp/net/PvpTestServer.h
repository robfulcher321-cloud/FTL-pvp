#pragma once

// FTL PvP test interface: the socket side (see PvpTestApi.cpp for what it is
// for). Knows nothing about FTL: lines of text in, lines of text out.
//
//  * listens on 127.0.0.1 only - never on an address another machine can reach;
//  * nothing here runs on its own thread: Poll() is called from the game's
//    main loop, so every request is handled on the game thread;
//  * a client that sends something that is not a line of the protocol is
//    dropped at once (a web page pointed at the port can do nothing).

#include <cstdint>
#include <string>
#include <vector>

namespace pvp
{

class TestServer
{
public:
    struct Request
    {
        int client = 0;
        std::string line;
    };

    TestServer();
    ~TestServer();

    // Tries firstPort, firstPort + 1, ... (two copies of FTL on one PC share
    // one pvp_config.txt; the second copy finds the first port taken).
    bool Start(uint16_t firstPort, int tries, std::string *problem);
    void Stop();
    bool Running() const { return listenSock != -1; }
    uint16_t Port() const { return port; }

    // Accepts, reads, writes. Complete lines are appended to `out`.
    void Poll(std::vector<Request> &out);
    void Reply(int client, const std::string &line); // a '\n' is added
    void Flush();                                    // sends what is queued; call after handling
    void Drop(int client);
    bool Authed(int client) const;
    bool Dropped(int client) const; // Drop() was called for it (or it is gone): its other requests of this Poll are not for handling
    void SetAuthed(int client);
    size_t Clients() const { return clients.size(); }

    static const size_t MAX_LINE = 1u << 20;
    static const size_t MAX_CLIENTS = 8;

private:
    struct Client
    {
        int id = 0;
        intptr_t sock = -1;
        bool authed = false, closing = false;
        std::string in, out;
    };
    Client *Find(int id);
    const Client *Find(int id) const;
    void CloseClient(Client &c);

    intptr_t listenSock = -1;
    uint16_t port = 0;
    int nextId = 1;
    std::vector<Client> clients;
};

} // namespace pvp
