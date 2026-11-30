// Socket code lives only in this file, so Winsock headers never meet the
// windows.h that the rest of Hyperspace pulls in through Global.h.

#include "PvpTransport.h"

#include <chrono>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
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
    state = State::Connected;
}

void Transport::Poll()
{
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
    if (err != 0 || FD_ISSET((sock_t)sock, &errSet)) { Fail("nobody answered at " + peerAddress); return; }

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
