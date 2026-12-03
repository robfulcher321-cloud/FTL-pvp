// Socket code lives only in this file, so Winsock headers never meet the
// windows.h that the rest of Hyperspace pulls in through Global.h.

#include "PvpTransport.h"

#include <chrono>
#include <cstring>
#include <cstdlib>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
static const intptr_t BAD_SOCK = (intptr_t)INVALID_SOCKET;
static int LastSockError() { return WSAGetLastError(); }
static bool WouldBlock(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEALREADY; }
static void CloseSock(intptr_t s) { closesocket((sock_t)s); }
static bool SetNonBlocking(intptr_t s)
{
    u_long on = 1;
    return ioctlsocket((sock_t)s, FIONBIO, &on) == 0;
}
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
static const intptr_t BAD_SOCK = -1;
static int LastSockError() { return errno; }
static bool WouldBlock(int e) { return e == EWOULDBLOCK || e == EAGAIN || e == EINPROGRESS || e == EALREADY; }
static void CloseSock(intptr_t s) { close((sock_t)s); }
static bool SetNonBlocking(intptr_t s)
{
    int flags = fcntl((sock_t)s, F_GETFL, 0);
    return flags != -1 && fcntl((sock_t)s, F_SETFL, flags | O_NONBLOCK) == 0;
}
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace pvp
{

static bool EnsureSocketsReady()
{
#ifdef _WIN32
    static bool started = false;
    if (!started)
    {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
        started = true;
    }
#endif
    return true;
}

static void SetNoDelay(intptr_t s)
{
    // Commands are tiny and time-critical; don't let the OS batch them.
    int on = 1;
    setsockopt((sock_t)s, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof(on));
}

uint64_t NowMs()
{
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

Transport::Transport() : listenSock(BAD_SOCK), sock(BAD_SOCK), state(State::Idle) {}

Transport::~Transport() { Close(); }

void Transport::Close()
{
    if (sock != BAD_SOCK) CloseSock(sock);
    if (listenSock != BAD_SOCK) CloseSock(listenSock);
    sock = BAD_SOCK;
    listenSock = BAD_SOCK;
    sendBuf.clear();
    recvBuf.clear();
    inbox.clear();
    peerAddress.clear();
    state = State::Idle;
    role = 0;
    waitingFor.clear();
    relayStage = 0;
    relayRoom.clear();
    relayLine.clear();
    steam = false;
    steamPeer = 0;
}

void Transport::Fail(const std::string &why)
{
    // Keep already-received frames so the caller can still read them.
    std::deque<std::vector<uint8_t>> keep;
    keep.swap(inbox);
    Close();
    inbox.swap(keep);
    lastError = why;
    state = State::Failed;
}

bool Transport::Connect(const std::string &ip, uint16_t port)
{
    Close();
    if (!EnsureSocketsReady()) { Fail("socket startup failed"); return false; }

    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) { Fail("bad IP address: " + ip); return false; }

    sock = (intptr_t)socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == BAD_SOCK) { Fail("could not create socket"); return false; }
    if (!SetNonBlocking(sock)) { Fail("could not make socket non-blocking"); return false; }

    int r = connect((sock_t)sock, (sockaddr *)&addr, sizeof(addr));
    if (r == 0)
    {
        peerAddress = ip;
        OnConnected();
        return true;
    }
    if (!WouldBlock(LastSockError())) { Fail("connect failed (error " + std::to_string(LastSockError()) + ")"); return false; }

    peerAddress = ip;
    state = State::Connecting;
    return true;
}

bool Transport::Listen(uint16_t port)
{
    Close();
    if (!EnsureSocketsReady()) { Fail("socket startup failed"); return false; }

    listenSock = (intptr_t)socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == BAD_SOCK) { Fail("could not create socket"); return false; }

#ifdef _WIN32
    // Windows' SO_REUSEADDR would let a second copy of FTL steal the port.
    int on = 1;
    setsockopt((sock_t)listenSock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof(on));
#else
    int on = 1;
    setsockopt((sock_t)listenSock, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
#endif

    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind((sock_t)listenSock, (sockaddr *)&addr, sizeof(addr)) != 0) { Fail("port " + std::to_string(port) + " is already in use"); return false; }
    if (listen((sock_t)listenSock, 1) != 0) { Fail("listen failed"); return false; }
    if (!SetNonBlocking(listenSock)) { Fail("could not make socket non-blocking"); return false; }

    state = State::Listening;
    return true;
}

void Transport::OnConnected()
{
    SetNoDelay(sock);
    if (relayStage == 1)
    {
        // Introduce ourselves to the relay; we are connected once it has paired us.
        std::string hello = "FTLPVP1 " + relayRoom + "\n";
        sendBuf.insert(sendBuf.end(), hello.begin(), hello.end());
        relayStage = 2;
        waitingFor = "the other player to join room '" + relayRoom + "' at the relay";
        return; // state stays Connecting
    }
    state = State::Connected;
}

// ---------------------------------------------------------------- relay

bool Transport::ConnectRelay(const std::string &host, uint16_t port, const std::string &room)
{
    Close();
    if (!EnsureSocketsReady()) { Fail("socket startup failed"); return false; }
    if (room.empty() || room.size() > 64 || room.find_first_of(" \r\n\t") != std::string::npos) { Fail("relay room name must be 1-64 characters without spaces"); return false; }
    // The relay is usually a name, not a number.
    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) { Fail("can't find the relay server '" + host + "'"); return false; }
    char ip[64] = {0};
    inet_ntop(AF_INET, &((sockaddr_in *)res->ai_addr)->sin_addr, ip, sizeof(ip));
    freeaddrinfo(res);
    std::string roomCopy = room;
    if (!Connect(ip, port)) return false;
    relayRoom = roomCopy;
    peerAddress = "relay " + host + " room " + relayRoom;
    waitingFor = "the relay server " + host;
    if (state == State::Connected)
    {
        // (connected at once: do what OnConnected would have)
        state = State::Connecting;
        relayStage = 1;
        OnConnected();
    }
    else relayStage = 1;
    return true;
}

// Stage 2: our hello goes out, the relay answers in lines: "WAIT" (we are
// first in the room), then "PEER H" / "PEER G" (paired; H = we were first and
// host). Everything after that line is the other player's bytes.
void Transport::PollRelayHello()
{
    while (!sendBuf.empty())
    {
        int n = send((sock_t)sock, (const char *)sendBuf.data(), (int)sendBuf.size(), MSG_NOSIGNAL);
        if (n > 0) { sendBuf.erase(sendBuf.begin(), sendBuf.begin() + n); continue; }
        if (n < 0 && WouldBlock(LastSockError())) break;
        Fail("lost the relay server");
        return;
    }
    for (;;)
    {
        char ch;
        int n = recv((sock_t)sock, &ch, 1, 0);
        if (n == 0) { Fail("the relay server closed the connection"); return; }
        if (n < 0)
        {
            if (WouldBlock(LastSockError())) return;
            Fail("lost the relay server");
            return;
        }
        if (ch == '\r') continue;
        if (ch != '\n')
        {
            if (relayLine.size() < 200) relayLine.push_back(ch);
            continue;
        }
        std::string line;
        line.swap(relayLine);
        if (line == "PEER H" || line == "PEER G")
        {
            role = line == "PEER H" ? 1 : 2;
            relayStage = 0;
            waitingFor.clear();
            state = State::Connected;
            return;
        }
        if (line.compare(0, 3, "ERR") == 0) { Fail("relay: " + line.substr(line.size() > 4 ? 4 : 3)); return; }
        // "WAIT" and anything unknown: keep waiting.
    }
}

// ---------------------------------------------------------------- Steam
//
// FTL's Steam build loads steam_api.dll and logs in as the player (app
// 212680). Its flat C interface (SteamAPI_ISteamNetworking_...) is used here
// through GetProcAddress, so nothing is linked and a copy without Steam just
// reports that it isn't there. Steam delivers "reliable" packets whole and in
// order (up to 1 MB), so one packet = one frame, no length prefix. A session
// is accepted by sending to the other side, which both players do.

#ifdef _WIN32
namespace
{
typedef void *(__cdecl *FindIfaceFn)(int hUser, const char *version);
typedef int (__cdecl *GetUserFn)();
typedef uint64_t (__cdecl *GetSteamIdFn)(intptr_t self);
typedef bool (__cdecl *SendP2PFn)(intptr_t self, uint64_t remote, const void *data, uint32_t size, int sendType, int channel);
typedef bool (__cdecl *AvailP2PFn)(intptr_t self, uint32_t *size, int channel);
typedef bool (__cdecl *ReadP2PFn)(intptr_t self, void *dest, uint32_t destSize, uint32_t *size, uint64_t *remote, int channel);
typedef bool (__cdecl *SessionFn)(intptr_t self, uint64_t remote);
typedef int (__cdecl *FriendCountFn)(intptr_t self, int flags);
typedef uint64_t (__cdecl *FriendByIndexFn)(intptr_t self, int index, int flags);
typedef const char *(__cdecl *FriendNameFn)(intptr_t self, uint64_t id);
typedef const char *(__cdecl *OwnNameFn)(intptr_t self);

struct SteamApi
{
    bool tried = false, ok = false;
    std::string problem;
    intptr_t user = 0, net = 0, friends = 0;
    GetSteamIdFn getId = nullptr;
    SendP2PFn sendP2P = nullptr;
    AvailP2PFn avail = nullptr;
    ReadP2PFn read = nullptr;
    SessionFn accept = nullptr, closeSession = nullptr;
    FriendCountFn friendCount = nullptr;
    FriendByIndexFn friendByIndex = nullptr;
    FriendNameFn friendName = nullptr;
    OwnNameFn ownName = nullptr;
    uint64_t me = 0;
};

const int STEAM_CHANNEL = 4170;   // ours alone (FTL itself sends no P2P packets)
const int STEAM_RELIABLE = 2;     // k_EP2PSendReliable
const int FRIENDS_IMMEDIATE = 4;  // k_EFriendFlagImmediate

SteamApi &Steam()
{
    static SteamApi s;
    if (s.tried) return s;
    s.tried = true;
    HMODULE dll = GetModuleHandleA("steam_api.dll");
    if (!dll) { s.problem = "this copy of FTL isn't running with Steam (steam_api.dll isn't loaded)"; return s; }
    FindIfaceFn find = (FindIfaceFn)GetProcAddress(dll, "SteamInternal_FindOrCreateUserInterface");
    GetUserFn getUser = (GetUserFn)GetProcAddress(dll, "SteamAPI_GetHSteamUser");
    s.getId = (GetSteamIdFn)GetProcAddress(dll, "SteamAPI_ISteamUser_GetSteamID");
    s.sendP2P = (SendP2PFn)GetProcAddress(dll, "SteamAPI_ISteamNetworking_SendP2PPacket");
    s.avail = (AvailP2PFn)GetProcAddress(dll, "SteamAPI_ISteamNetworking_IsP2PPacketAvailable");
    s.read = (ReadP2PFn)GetProcAddress(dll, "SteamAPI_ISteamNetworking_ReadP2PPacket");
    s.accept = (SessionFn)GetProcAddress(dll, "SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser");
    s.closeSession = (SessionFn)GetProcAddress(dll, "SteamAPI_ISteamNetworking_CloseP2PSessionWithUser");
    s.friendCount = (FriendCountFn)GetProcAddress(dll, "SteamAPI_ISteamFriends_GetFriendCount");
    s.friendByIndex = (FriendByIndexFn)GetProcAddress(dll, "SteamAPI_ISteamFriends_GetFriendByIndex");
    s.friendName = (FriendNameFn)GetProcAddress(dll, "SteamAPI_ISteamFriends_GetFriendPersonaName");
    s.ownName = (OwnNameFn)GetProcAddress(dll, "SteamAPI_ISteamFriends_GetPersonaName");
    if (!find || !getUser || !s.getId || !s.sendP2P || !s.avail || !s.read || !s.accept)
    {
        s.problem = "this steam_api.dll doesn't have the networking functions PvP needs";
        return s;
    }
    int hUser = getUser();
    if (hUser == 0) { s.problem = "Steam isn't running or FTL wasn't started through Steam"; return s; }
    // Interface versions of the Steam SDKs FTL has shipped with (newest first).
    static const char *userVersions[] = { "SteamUser020", "SteamUser021", "SteamUser019", "SteamUser018", nullptr };
    static const char *netVersions[] = { "SteamNetworking005", "SteamNetworking006", nullptr };
    static const char *friendVersions[] = { "SteamFriends017", "SteamFriends015", nullptr };
    for (int i = 0; userVersions[i] && !s.user; ++i) s.user = (intptr_t)find(hUser, userVersions[i]);
    for (int i = 0; netVersions[i] && !s.net; ++i) s.net = (intptr_t)find(hUser, netVersions[i]);
    for (int i = 0; friendVersions[i] && !s.friends; ++i) s.friends = (intptr_t)find(hUser, friendVersions[i]);
    if (!s.user || !s.net) { s.problem = "Steam didn't hand out its user / networking interface"; return s; }
    s.me = s.getId(s.user);
    if (s.me == 0) { s.problem = "not logged in to Steam"; return s; }
    s.ok = true;
    return s;
}

std::string LowerAscii(std::string v)
{
    for (char &ch : v) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    return v;
}
} // namespace
#endif

std::string Transport::SteamSelf()
{
#ifdef _WIN32
    SteamApi &s = Steam();
    if (!s.ok) return std::string();
    std::string out = std::to_string((unsigned long long)s.me);
    if (s.friends && s.ownName) { const char *n = s.ownName(s.friends); if (n && *n) out += std::string(" (") + n + ")"; }
    return out;
#else
    return std::string();
#endif
}

bool Transport::ConnectSteam(const std::string &peer)
{
    Close();
#ifdef _WIN32
    SteamApi &s = Steam();
    if (!s.ok) { Fail(s.problem); return false; }
    uint64_t id = 0;
    bool digits = peer.size() >= 15 && peer.size() <= 20 && peer.find_first_not_of("0123456789") == std::string::npos;
    if (digits) id = std::strtoull(peer.c_str(), nullptr, 10);
    else if (s.friends && s.friendCount && s.friendByIndex && s.friendName)
    {
        // A friend's name as Steam shows it (exact first, then "starts with").
        std::string want = LowerAscii(peer);
        int n = s.friendCount(s.friends, FRIENDS_IMMEDIATE);
        uint64_t partial = 0;
        int partials = 0;
        for (int i = 0; i < n && id == 0; ++i)
        {
            uint64_t f = s.friendByIndex(s.friends, i, FRIENDS_IMMEDIATE);
            const char *name = s.friendName(s.friends, f);
            std::string have = LowerAscii(name ? name : "");
            if (have == want) id = f;
            else if (!want.empty() && have.compare(0, want.size(), want) == 0) { partial = f; ++partials; }
        }
        if (id == 0 && partials == 1) id = partial;
        if (id == 0) { Fail(partials > 1 ? "more than one Steam friend's name starts with '" + peer + "'" : "no Steam friend called '" + peer + "' (use their 17-digit Steam ID instead)"); return false; }
    }
    if (id == 0 || id == s.me) { Fail(id == s.me ? "that Steam ID is your own" : "'" + peer + "' isn't a Steam ID or a friend's name"); return false; }
    steam = true;
    steamPeer = id;
    steamLastKnock = 0;
    role = s.me < id ? 1 : 2;
    peerAddress = "Steam " + std::to_string((unsigned long long)id);
    if (s.friends && s.friendName) { const char *n = s.friendName(s.friends, id); if (n && *n && std::string(n) != "[unknown]") peerAddress = std::string("Steam ") + n; }
    waitingFor = peerAddress + " to start FTL PvP with your Steam ID";
    // Whatever is left from an earlier session is not for this one.
    uint32_t size = 0;
    std::vector<uint8_t> junk;
    for (int guard = 0; guard < 4096 && s.avail(s.net, &size, STEAM_CHANNEL); ++guard)
    {
        junk.resize(size ? size : 1);
        uint64_t from = 0;
        if (!s.read(s.net, junk.data(), (uint32_t)junk.size(), &size, &from, STEAM_CHANNEL)) break;
    }
    s.accept(s.net, id);
    state = State::Connecting;
    return true;
#else
    (void)peer;
    Fail("Steam networking is only there on Windows");
    return false;
#endif
}

// Packets: first byte 0 = "knock" (I am here; sent twice a second until the
// link is up, and it is what accepts the session on Steam's side), 1 = one
// frame follows.
void Transport::PollSteam()
{
#ifdef _WIN32
    SteamApi &s = Steam();
    if (!s.ok) { Fail(s.problem); return; }
    uint64_t now = NowMs();
    if (state == State::Connecting && now - steamLastKnock >= 500)
    {
        steamLastKnock = now;
        uint8_t knock = 0;
        s.sendP2P(s.net, steamPeer, &knock, 1, STEAM_RELIABLE, STEAM_CHANNEL);
    }
    uint32_t size = 0;
    std::vector<uint8_t> buf;
    for (int guard = 0; guard < 4096 && s.avail(s.net, &size, STEAM_CHANNEL); ++guard)
    {
        if (size > MAX_FRAME_BYTES + 1) { Fail("received an oversized message; dropping connection"); return; }
        buf.resize(size ? size : 1);
        uint64_t from = 0;
        uint32_t got = 0;
        if (!s.read(s.net, buf.data(), (uint32_t)buf.size(), &got, &from, STEAM_CHANNEL)) break;
        if (from != steamPeer || got == 0) continue; // somebody else: not our opponent
        if (state == State::Connecting)
        {
            // They are there. One more knock so they hear us too.
            uint8_t knock = 0;
            s.sendP2P(s.net, steamPeer, &knock, 1, STEAM_RELIABLE, STEAM_CHANNEL);
            waitingFor.clear();
            state = State::Connected;
        }
        if (buf[0] == 1) inbox.emplace_back(buf.begin() + 1, buf.begin() + got);
    }
#endif
}

void Transport::Poll()
{
    if (steam) { if (state == State::Connecting || state == State::Connected) PollSteam(); return; }
    if (state == State::Connecting && relayStage == 2) { PollRelayHello(); return; }
    switch (state)
    {
    case State::Connecting: PollConnecting(); break;
    case State::Listening: PollListening(); break;
    case State::Connected: PollConnected(); break;
    default: break;
    }
}

void Transport::PollConnecting()
{
    fd_set writeSet, errSet;
    FD_ZERO(&writeSet);
    FD_ZERO(&errSet);
    FD_SET((sock_t)sock, &writeSet);
    FD_SET((sock_t)sock, &errSet);
    timeval tv = {0, 0};

    int r = select((int)sock + 1, nullptr, &writeSet, &errSet, &tv);
    if (r == 0) return; // still trying
    if (r < 0) { Fail("select failed while connecting"); return; }

    int err = 0;
    socklen_t len = sizeof(err);
    getsockopt((sock_t)sock, SOL_SOCKET, SO_ERROR, (char *)&err, &len);
    if (err != 0 || FD_ISSET((sock_t)sock, &errSet))
    {
        // The socket's own error says which kind of "nobody": refused = the machine answered and
        // nothing listens on that port (Windows 10061, Linux 111); timed out = no answer at all (10060 / 110).
        Fail("nobody answered at " + peerAddress + " (socket error " + std::to_string(err) + ")");
        return;
    }

    OnConnected();
}

void Transport::PollListening()
{
    sockaddr_in from;
    socklen_t len = sizeof(from);
    intptr_t s = (intptr_t)accept((sock_t)listenSock, (sockaddr *)&from, &len);
    if (s == BAD_SOCK)
    {
        if (!WouldBlock(LastSockError())) Fail("accept failed");
        return;
    }

    // 1v1: stop listening once we have our opponent.
    CloseSock(listenSock);
    listenSock = BAD_SOCK;

    sock = s;
    if (!SetNonBlocking(sock)) { Fail("could not make socket non-blocking"); return; }

    char buf[64] = {0};
    inet_ntop(AF_INET, &from.sin_addr, buf, sizeof(buf));
    peerAddress = buf;
    OnConnected();
}

bool Transport::Adopt(intptr_t accepted, const std::string &peer)
{
    Close();
    sock = accepted;
    if (!SetNonBlocking(sock)) { Fail("could not make socket non-blocking"); return false; }
    peerAddress = peer;
    OnConnected();
    return true;
}

// ---------------------------------------------------------------- listener (many connections)

Listener::Listener() : sock(BAD_SOCK) {}
Listener::~Listener() { Close(); }
bool Listener::IsOpen() const { return sock != BAD_SOCK; }

void Listener::Close()
{
    if (sock != BAD_SOCK) CloseSock(sock);
    sock = BAD_SOCK;
    port = 0;
}

bool Listener::Listen(uint16_t p)
{
    Close();
    if (!EnsureSocketsReady()) { lastError = "socket startup failed"; return false; }
    sock = (intptr_t)socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == BAD_SOCK) { lastError = "could not create socket"; return false; }
    int on = 1;
#ifdef _WIN32
    setsockopt((sock_t)sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof(on));
#else
    setsockopt((sock_t)sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
#endif
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(p);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind((sock_t)sock, (sockaddr *)&addr, sizeof(addr)) != 0) { Close(); lastError = "port " + std::to_string(p) + " is already in use"; return false; }
    if (listen((sock_t)sock, 16) != 0 || !SetNonBlocking(sock)) { Close(); lastError = "listen failed"; return false; }
    port = p;
    return true;
}

bool Listener::Accept(intptr_t &out, std::string &peer)
{
    if (sock == BAD_SOCK) return false;
    sockaddr_in from;
    socklen_t len = sizeof(from);
    intptr_t s = (intptr_t)accept((sock_t)sock, (sockaddr *)&from, &len);
    if (s == BAD_SOCK) return false;
    char buf[64] = {0};
    inet_ntop(AF_INET, &from.sin_addr, buf, sizeof(buf));
    peer = buf;
    out = s;
    return true;
}

// ---------------------------------------------------------------- UDP (finding games)

UdpSocket::UdpSocket() : sock(BAD_SOCK) {}
UdpSocket::~UdpSocket() { Close(); }
bool UdpSocket::IsOpen() const { return sock != BAD_SOCK; }

void UdpSocket::Close()
{
    if (sock != BAD_SOCK) CloseSock(sock);
    sock = BAD_SOCK;
}

bool UdpSocket::Open(uint16_t port, const std::string &bindIp)
{
    Close();
    if (!EnsureSocketsReady()) { lastError = "socket startup failed"; return false; }
    sock = (intptr_t)socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == BAD_SOCK) { lastError = "could not create socket"; return false; }
    int on = 1;
    setsockopt((sock_t)sock, SOL_SOCKET, SO_BROADCAST, (const char *)&on, sizeof(on));
    if (port) setsockopt((sock_t)sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (!bindIp.empty() && inet_pton(AF_INET, bindIp.c_str(), &addr.sin_addr) != 1) { Close(); lastError = "bad address " + bindIp; return false; }
    if (bind((sock_t)sock, (sockaddr *)&addr, sizeof(addr)) != 0) { int e = LastSockError(); Close(); lastError = "could not bind UDP port " + std::to_string(port) + " (error " + std::to_string(e) + ")"; return false; }
    if (!SetNonBlocking(sock)) { Close(); lastError = "could not make socket non-blocking"; return false; }
    return true;
}

bool UdpSocket::SendTo(const std::string &ip, uint16_t port, const std::vector<uint8_t> &data)
{
    if (sock == BAD_SOCK) return false;
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) return false;
    int n = sendto((sock_t)sock, (const char *)data.data(), (int)data.size(), 0, (sockaddr *)&addr, sizeof(addr));
    if (n < 0) lastError = "sendto " + ip + " failed (error " + std::to_string(LastSockError()) + ")";
    return n == (int)data.size();
}

bool UdpSocket::Recv(std::vector<uint8_t> &data, std::string &fromIp, uint16_t &fromPort)
{
    if (sock == BAD_SOCK) return false;
    uint8_t buf[1500];
    sockaddr_in from;
    socklen_t len = sizeof(from);
    int n = recvfrom((sock_t)sock, (char *)buf, sizeof(buf), 0, (sockaddr *)&from, &len);
    if (n <= 0) return false; // nothing waiting (or an ICMP "port unreachable" from an earlier send: ignored)
    data.assign(buf, buf + n);
    char ip[64] = {0};
    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
    fromIp = ip;
    fromPort = ntohs(from.sin_port);
    return true;
}

std::vector<std::string> UdpSocket::LocalAddresses()
{
    std::vector<std::string> out;
    if (!EnsureSocketsReady()) return out;
    char host[256] = {0};
    if (gethostname(host, sizeof(host) - 1) != 0) return out;
    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo *res = nullptr;
    if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return out;
    for (addrinfo *a = res; a; a = a->ai_next)
    {
        char ip[64] = {0};
        inet_ntop(AF_INET, &((sockaddr_in *)a->ai_addr)->sin_addr, ip, sizeof(ip));
        std::string s = ip;
        if (s.compare(0, 4, "127.") == 0 || s == "0.0.0.0") continue;
        bool have = false;
        for (const std::string &o : out) if (o == s) have = true;
        if (!have) out.push_back(s);
    }
    freeaddrinfo(res);
    return out;
}

void Transport::PollConnected()
{
    // Send whatever is queued.
    while (!sendBuf.empty())
    {
        int n = send((sock_t)sock, (const char *)sendBuf.data(), (int)sendBuf.size(), MSG_NOSIGNAL);
        if (n > 0)
        {
            sendBuf.erase(sendBuf.begin(), sendBuf.begin() + n);
            continue;
        }
        if (n < 0 && WouldBlock(LastSockError())) break;
        Fail("connection lost while sending");
        return;
    }

    // Read everything available. If the peer closed, still deliver whatever
    // arrived before the close (their goodbye / rejection reason).
    uint8_t chunk[16384];
    std::string closedReason;
    for (;;)
    {
        int n = recv((sock_t)sock, (char *)chunk, sizeof(chunk), 0);
        if (n > 0)
        {
            recvBuf.insert(recvBuf.end(), chunk, chunk + n);
            continue;
        }
        if (n == 0) { closedReason = "opponent closed the connection"; break; }
        if (WouldBlock(LastSockError())) break;
        closedReason = "connection lost";
        break;
    }

    SplitFrames();
    if (!closedReason.empty() && state == State::Connected) Fail(closedReason);
}

void Transport::SplitFrames()
{
    // Split into frames: [u32 little-endian length][payload].
    size_t offset = 0;
    while (recvBuf.size() - offset >= 4)
    {
        const uint8_t *p = recvBuf.data() + offset;
        uint32_t len = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        if (len > MAX_FRAME_BYTES) { Fail("received an oversized message; dropping connection"); return; }
        if (recvBuf.size() - offset - 4 < len) break;
        inbox.emplace_back(p + 4, p + 4 + len);
        offset += 4 + len;
    }
    if (offset > 0) recvBuf.erase(recvBuf.begin(), recvBuf.begin() + offset);
}

void Transport::SendFrame(const std::vector<uint8_t> &frame)
{
    if (state != State::Connected) return;
#ifdef _WIN32
    if (steam)
    {
        SteamApi &s = Steam();
        std::vector<uint8_t> packet;
        packet.reserve(frame.size() + 1);
        packet.push_back(1);
        packet.insert(packet.end(), frame.begin(), frame.end());
        if (s.ok && !s.sendP2P(s.net, steamPeer, packet.data(), (uint32_t)packet.size(), STEAM_RELIABLE, STEAM_CHANNEL)) Fail("Steam couldn't send to the opponent");
        return;
    }
#endif
    uint32_t len = (uint32_t)frame.size();
    uint8_t header[4] = {(uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24)};
    sendBuf.insert(sendBuf.end(), header, header + 4);
    sendBuf.insert(sendBuf.end(), frame.begin(), frame.end());
}

bool Transport::PopFrame(std::vector<uint8_t> &out)
{
    if (inbox.empty()) return false;
    out = std::move(inbox.front());
    inbox.pop_front();
    return true;
}

} // namespace pvp
