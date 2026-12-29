#include "../src/Socket.h"
#include "../src/ServerSocket.h"
#include "../src/DatagramSocket.h"
#include <stdio.h>
#include <vector>
#include <cstring>

#ifdef WINNFSD_RACE_TEST
// Run on the accept thread itself so no connection can leave the queue
// during the burst. Use the actual loopback port assigned by the OS.
static bool queueBurst(SOCKET listener) {
    sockaddr_in addr = {};
    int size = sizeof(addr);
    if (getsockname(listener, (sockaddr *)&addr, &size) ||
        addr.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) return false;

    const unsigned burst = 30;
    std::vector<SOCKET> clients;
    const ULONGLONG deadline = GetTickCount64() + 3000;
    unsigned connected = 0;
    for (; connected < burst; ++connected) {
        SOCKET client = socket(AF_INET, SOCK_STREAM, 0);
        if (client == INVALID_SOCKET) break;
        clients.push_back(client);
        u_long nonblocking = 1;
        if (ioctlsocket(client, FIONBIO, &nonblocking)) break;
        if (connect(client, (sockaddr *)&addr, size) == 0) continue;
        if (WSAGetLastError() != WSAEWOULDBLOCK) break;
        const auto now = GetTickCount64();
        if (now >= deadline) break;
        const long ms = static_cast<long>(deadline - now);
        timeval timeout = {ms / 1000, (ms % 1000) * 1000};
        fd_set writable = {};
        FD_SET(client, &writable);
        fd_set failed = writable;
        if (select(0, NULL, &writable, &failed, &timeout) != 1 || !FD_ISSET(client, &writable)) break;
    }
    for (SOCKET client : clients) closesocket(client);
    printf("TCP backlog: %u/%u connections queued before accept with three workers\n", connected, burst);
    return connected == burst;
}

static HANDLE burstDone;
static bool burstPassed;

// The first pool test must still receive its request after a queued peer resets.
SOCKET TestAccept(SOCKET listener, sockaddr *remote, int *size) {
    static LONG injected = 0;
    if (InterlockedExchange(&injected, 1) == 0) {
        WSASetLastError(WSAECONNRESET);
        return INVALID_SOCKET;
    }
    if (burstDone && WaitForSingleObject(burstDone, 0) == WAIT_TIMEOUT) {
        burstPassed = queueBurst(listener);
        SetEvent(burstDone);
    }
    return accept(listener, remote, size);
}

static bool testPortmapBacklog() {
    CServerSocket server;
    burstDone = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!burstDone) return false;
    char loopback[] = "127.0.0.1";
    g_sInAddr = loopback;
    burstPassed = false;
    const bool done = server.Open(0, 3) && WaitForSingleObject(burstDone, 5000) == WAIT_OBJECT_0;
    server.Close();
    CloseHandle(burstDone);
    burstDone = NULL;
    g_sInAddr = NULL;
    return done && burstPassed;
}
#endif

class FramingListener : public ISocketListener {
public:
    HANDLE done;
    bool valid;
    FramingListener() : done(CreateEvent(NULL, FALSE, FALSE, NULL)), valid(false) {}
    ~FramingListener() { CloseHandle(done); }
    void SocketReceived(CSocket *socket) {
        unsigned char record[44] = {};
        IInputStream *stream = socket->GetInputStream();
        valid = stream->Read(record, sizeof(record)) == sizeof(record) && record[0] == 0x80 &&
            record[1] == 0 && record[2] == 0 && record[3] == 40;
        for (int i = 0; i < 40 && valid; ++i) valid = record[i + 4] == i;
        SetEvent(done);
    }
};

static bool testFragmentedRecords() {
    SOCKET server = socket(AF_INET, SOCK_STREAM, 0), client = INVALID_SOCKET;
    if (server == INVALID_SOCKET) return false;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof(addr);
    if (bind(server, (sockaddr *)&addr, size) || getsockname(server, (sockaddr *)&addr, &size) || listen(server, 1)) return false;
    client = socket(AF_INET, SOCK_STREAM, 0);
    if (client == INVALID_SOCKET || connect(client, (sockaddr *)&addr, size)) return false;
    SOCKET peer = accept(server, NULL, NULL);
    closesocket(server);
    if (peer == INVALID_SOCKET) return false;
    FramingListener listener;
    CSocket subject(SOCK_STREAM);
    subject.Open(peer, &listener);
    unsigned char record[44] = { 0x80, 0, 0, 40 };
    for (int i = 0; i < 40; ++i) record[i + 4] = (unsigned char)i;
    bool ok = send(client, (const char *)record, 2, 0) == 2 &&
        WaitForSingleObject(listener.done, 100) == WAIT_TIMEOUT &&
        send(client, (const char *)record + 2, 42, 0) == 42 &&
        WaitForSingleObject(listener.done, 3000) == WAIT_OBJECT_0 && listener.valid;
    unsigned char first[24] = { 0, 0, 0, 20 }, last[24] = { 0x80, 0, 0, 20 };
    memcpy(first + 4, record + 4, 20);
    memcpy(last + 4, record + 24, 20);
    listener.valid = false;
    ok = ok && send(client, (const char *)first, sizeof(first), 0) == sizeof(first) &&
        WaitForSingleObject(listener.done, 100) == WAIT_TIMEOUT &&
        send(client, (const char *)last, sizeof(last), 0) == sizeof(last) &&
        WaitForSingleObject(listener.done, 3000) == WAIT_OBJECT_0 && listener.valid;
    closesocket(client);
    subject.Close();
    return ok;
}

class Listener : public ISocketListener {
public:
    HANDLE done;
    HANDLE thread;
    bool destroy;
    Listener(bool shouldDestroy) : thread(NULL), destroy(shouldDestroy) { done = CreateEvent(NULL, TRUE, FALSE, NULL); }
    ~Listener() { if (thread) CloseHandle(thread); CloseHandle(done); }
    void SocketReceived(CSocket *socket) {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
        if (destroy) delete socket;
        else socket->Close();
        SetEvent(done);
    }
};

class LargeListener : public ISocketListener {
public:
    HANDLE done;
    std::vector<char> payload;
    LargeListener() : payload(512 * 1024, 'x') { done = CreateEvent(NULL, TRUE, FALSE, NULL); }
    ~LargeListener() { CloseHandle(done); }
    void SocketReceived(CSocket *socket) {
        socket->GetOutputStream()->Write(&payload[0], (unsigned int)payload.size());
        socket->Send();
        SetEvent(done);
    }
};

class HelperCloseListener : public ISocketListener {
public:
    HANDLE done;
    bool returned;
    HelperCloseListener() : done(CreateEvent(NULL, TRUE, FALSE, NULL)), returned(false) {}
    ~HelperCloseListener() { CloseHandle(done); }
    static DWORD WINAPI CloseFromHelper(void *arg) {
        static_cast<CSocket *>(arg)->Close();
        return 0;
    }
    void SocketReceived(CSocket *socket) {
        HANDLE helper = CreateThread(NULL, 0, CloseFromHelper, socket, 0, NULL);
        returned = helper && WaitForSingleObject(helper, 2000) == WAIT_OBJECT_0;
        if (helper) CloseHandle(helper);
        SetEvent(done);
    }
};

static bool testPoolHelperClose() {
    SOCKET probe = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof(addr);
    if (probe == INVALID_SOCKET || bind(probe, (sockaddr *)&addr, size) || getsockname(probe, (sockaddr *)&addr, &size)) return false;
    closesocket(probe);
    char loopback[] = "127.0.0.1";
    g_sInAddr = loopback;
    HelperCloseListener listener;
    CServerSocket server;
    server.SetListener(&listener);
    if (!server.Open(ntohs(addr.sin_port), 1)) return false;
    SOCKET client = socket(AF_INET, SOCK_STREAM, 0);
    if (client == INVALID_SOCKET || connect(client, (sockaddr *)&addr, size)) return false;
    char record[44] = {};
    record[0] = (char)0x80;
    record[3] = 40;
    bool ok = send(client, record, sizeof(record), 0) == sizeof(record) &&
        WaitForSingleObject(listener.done, 3000) == WAIT_OBJECT_0 && listener.returned;
    closesocket(client);
    server.Close();
    return ok;
}

static bool testLargeSend(bool interrupt) {
    SOCKET server = socket(AF_INET, SOCK_STREAM, 0), client = INVALID_SOCKET;
    if (server == INVALID_SOCKET) return false;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int addrSize = sizeof(addr);
    if (bind(server, (sockaddr *)&addr, addrSize) || getsockname(server, (sockaddr *)&addr, &addrSize) || listen(server, 1)) return false;
    client = socket(AF_INET, SOCK_STREAM, 0);
    if (client == INVALID_SOCKET || connect(client, (sockaddr *)&addr, addrSize)) return false;
    SOCKET peer = accept(server, NULL, NULL);
    closesocket(server);
    if (peer == INVALID_SOCKET) return false;
    int sendBuffer = 1024, timeout = 3000;
    setsockopt(peer, SOL_SOCKET, SO_SNDBUF, (char *)&sendBuffer, sizeof(sendBuffer));
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
    LargeListener listener;
    CSocket subject(SOCK_STREAM);
    subject.Open(peer, &listener);
    char record[44] = {};
    record[0] = (char)0x80;
    record[3] = 40;
    if (send(client, record, sizeof(record), 0) != sizeof(record)) return false;
    unsigned int received = 0;
    char buffer[4096];
    while (received < listener.payload.size()) {
        int n = recv(client, buffer, sizeof(buffer), 0);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i) if (buffer[i] != 'x') return false;
        received += n;
        if (interrupt) break;
    }
    if (interrupt) {
        linger reset = { 1, 0 };
        setsockopt(client, SOL_SOCKET, SO_LINGER, (char *)&reset, sizeof(reset));
    }
    closesocket(client);
    bool completed = WaitForSingleObject(listener.done, 5000) == WAIT_OBJECT_0;
    subject.Close();
    return completed && (interrupt ? received > 0 : received == listener.payload.size());
}

static bool testPoolDelete() {
    SOCKET probe = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof(addr);
    if (probe == INVALID_SOCKET || bind(probe, (sockaddr *)&addr, size) || getsockname(probe, (sockaddr *)&addr, &size)) return false;
    closesocket(probe);
    char loopback[] = "127.0.0.1";
    g_sInAddr = loopback;
    Listener listener(true);
    CServerSocket server;
    server.SetListener(&listener);
    if (!server.Open(ntohs(addr.sin_port), 1)) return false;
    bool ok = true;
    for (int i = 0; i < 10 && ok; ++i) {
        ResetEvent(listener.done);
        if (listener.thread) { CloseHandle(listener.thread); listener.thread = NULL; }
        SOCKET client = socket(AF_INET, SOCK_STREAM, 0);
        if (client == INVALID_SOCKET || connect(client, (sockaddr *)&addr, size)) { ok = false; break; }
        char record[44] = {};
        record[0] = (char)0x80;
        record[3] = 40;
        ok = send(client, record, sizeof(record), 0) == sizeof(record) &&
            WaitForSingleObject(listener.done, 3000) == WAIT_OBJECT_0 && listener.thread &&
            WaitForSingleObject(listener.thread, 3000) == WAIT_OBJECT_0;
        closesocket(client);
    }
    server.Close();
    return ok;
}

static unsigned long long processCpuTime() {
    FILETIME creation, exit, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) return 0;
    ULARGE_INTEGER k, u;
    k.LowPart = kernel.dwLowDateTime; k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
    return k.QuadPart + u.QuadPart;
}

static bool testUdpReceiveFailure() {
    SOCKET socketHandle = socket(AF_INET, SOCK_DGRAM, 0);
    if (socketHandle == INVALID_SOCKET) return false;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(socketHandle, (sockaddr *)&addr, sizeof(addr))) return false;
    CSocket subject(SOCK_DGRAM);
    subject.Open(socketHandle, NULL);
    Sleep(100);
    // Force recvfrom to fail; no new sockets are created before subject closes.
    closesocket(socketHandle);
    for (int i = 0; i < 200 && subject.Active(); ++i) Sleep(10);
    if (subject.Active()) return false;
    unsigned long long before = processCpuTime();
    Sleep(1000);
    unsigned long long elapsed = processCpuTime() - before;
    subject.Close();
    printf("UDP receive failure: CPU %.3f seconds over 1 second\n", elapsed / 10000000.0);
    return elapsed < 5000000ULL;
}

static bool test(int type, bool destroy) {
    SOCKET server = socket(AF_INET, type, 0), client = INVALID_SOCKET, peer = INVALID_SOCKET;
    if (server == INVALID_SOCKET) return false;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof(addr);
    if (bind(server, (sockaddr *)&addr, size) || getsockname(server, (sockaddr *)&addr, &size)) return false;
    client = socket(AF_INET, type, 0);
    if (client == INVALID_SOCKET) return false;
    if (type == SOCK_STREAM) {
        if (listen(server, 1) || connect(client, (sockaddr *)&addr, size)) return false;
        peer = accept(server, NULL, NULL);
        closesocket(server);
        if (peer == INVALID_SOCKET) return false;
    } else peer = server;
    Listener listener(destroy);
    CSocket *subject = new CSocket(type);
    subject->Open(peer, &listener);
    char record[44] = {};
    record[0] = (char)0x80;
    record[3] = 40;
    int result = type == SOCK_STREAM ? send(client, record, sizeof(record), 0) :
        sendto(client, record, sizeof(record), 0, (sockaddr *)&addr, size);
    bool ok = result == sizeof(record) && WaitForSingleObject(listener.done, 3000) == WAIT_OBJECT_0;
    if (ok) ok = listener.thread && WaitForSingleObject(listener.thread, 3000) == WAIT_OBJECT_0;
    if (!destroy) delete subject;
    closesocket(client);
    return ok;
}

int main() {
    CSocketStream stream;
    stream.Seek(-4, SEEK_CUR);
    char byte = 'x';
    stream.Write(&byte, 1);
    stream.Seek(0x7fffffff, SEEK_CUR);
    stream.Write(NULL, 0xffffffffU);
    if (stream.GetPosition() != 1 || stream.GetOutputSize() != 1) return 1;
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    for (int port : {-1, 65536}) {
        CServerSocket tcp;
        CDatagramSocket udp;
        if (tcp.Open(port, 1) || udp.Open(port)) {
            fprintf(stderr, "listener accepted invalid port %d\n", port);
            return 1;
        }
    }
    for (int i = 0; i < 30; ++i) {
        if (!test(SOCK_STREAM, false) || !test(SOCK_STREAM, true) ||
            !test(SOCK_DGRAM, false) || !test(SOCK_DGRAM, true)) {
            fprintf(stderr, "callback lifecycle test failed at iteration %d\n", i);
            return 1;
        }
    }
    if (!testFragmentedRecords() || !testLargeSend(false) || !testLargeSend(true) || !testPoolDelete() || !testPoolHelperClose() || !testUdpReceiveFailure()) {
        fprintf(stderr, "large send, interrupted send, pool reuse or UDP receive failure failed\n");
        return 1;
    }
#ifdef WINNFSD_RACE_TEST
    if (!testPortmapBacklog()) {
        fprintf(stderr, "portmapper TCP backlog test failed\n");
        return 1;
    }
#endif
    WSACleanup();
    puts("TCP fragmented records; TCP and UDP callback close/delete: 120 cases; large send, interrupted send and pool reuse passed");
    return 0;
}
