// FTL PvP test interface: sockets. Like PvpTransport.cpp, socket headers stay
// in this file so Winsock never meets the windows.h Hyperspace pulls in.

#include "PvpTestServer.h"

#include <algorithm>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET tsock_t;
static int TsLastError() { return WSAGetLastError(); }
static bool TsWouldBlock(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
static void TsClose(intptr_t s) { closesocket((tsock_t)s); }
static bool TsNonBlocking(intptr_t s)
{
    u_long on = 1;
    return ioctlsocket((tsock_t)s, FIONBIO, &on) == 0;
}
static bool TsStartup()
{
    static bool started = false;
    if (!started)
    {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
        started = true;
    }
    return true;
}
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int tsock_t;
static int TsLastError() { return errno; }
static bool TsWouldBlock(int e) { return e == EWOULDBLOCK || e == EAGAIN || e == EINPROGRESS; }
static void TsClose(intptr_t s) { close((tsock_t)s); }
static bool TsNonBlocking(intptr_t s)
{
    int flags = fcntl((tsock_t)s, F_GETFL, 0);
    return flags != -1 && fcntl((tsock_t)s, F_SETFL, flags | O_NONBLOCK) == 0;
}
static bool TsStartup() { return true; }
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace pvp
{

TestServer::TestServer() {}
TestServer::~TestServer() { Stop(); }

bool TestServer::Start(uint16_t firstPort, int tries, std::string *problem)
{
    Stop();
    if (!TsStartup()) { if (problem) *problem = "socket startup failed"; return false; }
    if (tries < 1) tries = 1;
    for (int i = 0; i < tries; ++i)
    {
        unsigned want = (unsigned)firstPort + (unsigned)i;
        if (want == 0 || want > 65535) break;
        intptr_t s = (intptr_t)socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == (intptr_t)-1) { if (problem) *problem = "could not create a socket"; return false; }
        int on = 1;
#ifdef _WIN32
        // Windows' SO_REUSEADDR would let the second copy of FTL share the
        // first copy's port; each copy must get its own.
        setsockopt((tsock_t)s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof(on));
#else
        setsockopt((tsock_t)s, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
#endif
        sockaddr_in addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)want);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // this PC only, always
        if (bind((tsock_t)s, (sockaddr *)&addr, sizeof(addr)) == 0 && listen((tsock_t)s, 4) == 0 && TsNonBlocking(s))
        {
            listenSock = s;
            port = (uint16_t)want;
            return true;
        }
        TsClose(s);
    }
    if (problem) *problem = "ports " + std::to_string(firstPort) + " - " + std::to_string((unsigned)firstPort + (unsigned)tries - 1) + " are all in use";
    return false;
}

void TestServer::CloseClient(Client &c)
{
    if (c.sock != -1) TsClose(c.sock);
    c.sock = -1;
}

void TestServer::Stop()
{
    for (Client &c : clients) CloseClient(c);
    clients.clear();
    if (listenSock != -1) TsClose(listenSock);
    listenSock = -1;
    port = 0;
}

TestServer::Client *TestServer::Find(int id)
{
    for (Client &c : clients) if (c.id == id) return &c;
    return nullptr;
}
const TestServer::Client *TestServer::Find(int id) const
{
    for (const Client &c : clients) if (c.id == id) return &c;
    return nullptr;
}

bool TestServer::Authed(int client) const
{
    const Client *c = Find(client);
    return c && c->authed;
}
bool TestServer::Dropped(int client) const
{
    const Client *c = Find(client);
    return !c || c->closing || c->sock == -1;
}
void TestServer::SetAuthed(int client)
{
    if (Client *c = Find(client)) c->authed = true;
}

void TestServer::Reply(int client, const std::string &line)
{
    Client *c = Find(client);
    if (!c || c->sock == -1) return;
    c->out += line;
    c->out += '\n';
}

void TestServer::Drop(int client)
{
    // Closed once what is queued for it (the reason, usually) has gone out.
    if (Client *c = Find(client)) c->closing = true;
}

void TestServer::Poll(std::vector<Request> &out)
{
    if (listenSock == -1) return;

    for (;;)
    {
        sockaddr_in from;
        socklen_t len = sizeof(from);
        intptr_t s = (intptr_t)accept((tsock_t)listenSock, (sockaddr *)&from, &len);
        if (s == (intptr_t)-1) break;
        // Belt and braces: the socket is bound to 127.0.0.1, so nothing else can arrive.
        bool local = from.sin_family == AF_INET && (ntohl(from.sin_addr.s_addr) >> 24) == 127;
        if (!local || clients.size() >= MAX_CLIENTS || !TsNonBlocking(s)) { TsClose(s); continue; }
        int on = 1;
        setsockopt((tsock_t)s, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof(on));
        Client c;
        c.id = nextId++;
        c.sock = s;
        clients.push_back(c);
    }

    char buf[16384];
    for (Client &c : clients)
    {
        if (c.sock == -1) continue;
        // read
        while (!c.closing)
        {
            int n = (int)recv((tsock_t)c.sock, buf, (int)sizeof(buf), 0);
            if (n > 0)
            {
                c.in.append(buf, (size_t)n);
                if (c.in.size() > MAX_LINE + sizeof(buf)) break;
                continue;
            }
            if (n == 0 || !TsWouldBlock(TsLastError())) CloseClient(c);
            break;
        }
        if (c.sock == -1) continue;
        // lines
        size_t start = 0;
        while (!c.closing)
        {
            size_t nl = c.in.find('\n', start);
            if (nl == std::string::npos) break;
            size_t end = nl;
            if (end > start && c.in[end - 1] == '\r') --end;
            if (end > start)
            {
                Request r;
                r.client = c.id;
                r.line.assign(c.in, start, end - start);
                out.push_back(r);
            }
            start = nl + 1;
        }
        c.in.erase(0, start);
        if (c.in.size() > MAX_LINE) { c.out += "{\"ok\":false,\"error\":\"line too long\"}\n"; c.closing = true; c.in.clear(); }
    }
}

} // namespace pvp

// Sending is separate from Poll so replies written while handling a request
// leave in the same frame.
void pvp::TestServer::Flush()
{
    for (Client &c : clients)
    {
        if (c.sock == -1) continue;
        while (!c.out.empty())
        {
            int n = (int)send((tsock_t)c.sock, c.out.data(), (int)std::min<size_t>(c.out.size(), 65536), MSG_NOSIGNAL);
            if (n > 0) { c.out.erase(0, (size_t)n); continue; }
            if (!TsWouldBlock(TsLastError())) CloseClient(c);
            break;
        }
        if (c.sock != -1 && c.closing && c.out.empty()) CloseClient(c);
        // A client that doesn't read: don't let its queue grow for ever.
        if (c.sock != -1 && c.out.size() > (64u << 20)) CloseClient(c);
    }
    for (size_t i = 0; i < clients.size();)
    {
        if (clients[i].sock == -1) clients.erase(clients.begin() + (long)i);
        else ++i;
    }
}
