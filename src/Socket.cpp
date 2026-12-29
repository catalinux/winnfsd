#include "Socket.h"
#include <process.h>

#ifndef SD_BOTH
#define SD_BOTH 2 // winsock.h predates the Winsock 2 constant
#endif

unsigned long g_listenAddress = INADDR_ANY;

static constexpr DWORD TCP_RECORD_TIMEOUT_MS = 120000;
static constexpr DWORD TCP_SEND_TIMEOUT_MS = 30000;

struct CSocket::State
{
    int m_nType;
    SOCKET m_Socket;
    sockaddr_in m_RemoteAddr;
    ISocketListener *m_pListener;
    CSocketStream m_SocketStream;
    bool m_bActive, m_bStopping, m_bPoolOwned;
    HANDLE m_hThread;
    unsigned int m_dwThreadId;
    int m_nLastSendError;
    bool m_bInCallback;
    CRITICAL_SECTION m_StateLock, m_LifecycleLock, m_StreamLock;

    explicit State(int type) : m_nType(type), m_Socket(INVALID_SOCKET),
        m_pListener(NULL), m_bActive(false), m_bStopping(false), m_bPoolOwned(false),
        m_hThread(NULL), m_dwThreadId(0), m_nLastSendError(0), m_bInCallback(false)
    {
        memset(&m_RemoteAddr, 0, sizeof(m_RemoteAddr));
        InitializeCriticalSection(&m_StateLock);
        InitializeCriticalSection(&m_LifecycleLock);
        InitializeCriticalSection(&m_StreamLock);
    }
    ~State()
    {
        if (m_Socket != INVALID_SOCKET) closesocket(m_Socket);
        if (m_hThread != NULL) CloseHandle(m_hThread);
        DeleteCriticalSection(&m_StreamLock);
        DeleteCriticalSection(&m_LifecycleLock);
        DeleteCriticalSection(&m_StateLock);
    }
};

static unsigned int __stdcall ThreadProc(void *lpParameter)
{
    CSocket *pSocket;

    pSocket = (CSocket *)lpParameter;
    pSocket->Run();

    return 0;
}

static bool ReceiveExact(SOCKET socket, unsigned char *buffer, unsigned int size,
                         ULONGLONG deadline)
{
    while (size > 0) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadline) return false;

        DWORD remaining = static_cast<DWORD>(deadline - now);
        timeval timeout = { static_cast<long>(remaining / 1000),
                            static_cast<long>((remaining % 1000) * 1000) };
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(socket, &readable);
        if (select(0, &readable, NULL, NULL, &timeout) <= 0) return false;

        int received = recv(socket, (char *)buffer, size, 0);
        if (received <= 0) {
            return false;
        }
        buffer += received;
        size -= received;
    }
    return true;
}

CSocket::CSocket(int nType) : m_state(std::make_shared<State>(nType)),
    m_bCallbackView(false), m_bDetachView(false)
{
}

CSocket::CSocket(std::shared_ptr<State> state, std::shared_ptr<bool> viewAlive)
    : m_state(state), m_viewAlive(viewAlive), m_bCallbackView(true), m_bDetachView(false)
{
}

CSocket::~CSocket()
{
    if (m_bCallbackView) *m_viewAlive = false;
    if (!m_bDetachView) Close();
}

void CSocket::SetPoolOwned(void)
{
    std::shared_ptr<State> state = m_state;
    EnterCriticalSection(&state->m_StateLock);
    state->m_bPoolOwned = true;
    LeaveCriticalSection(&state->m_StateLock);
}

int CSocket::GetType(void)
{
    std::shared_ptr<State> state = m_state;
    return state->m_nType;  //socket type
}

void CSocket::Open(SOCKET socket, ISocketListener *pListener, struct sockaddr_in *pRemoteAddr)
{
    std::shared_ptr<State> state = m_state;
    EnterCriticalSection(&state->m_StateLock);
    bool self = state->m_hThread != NULL && GetCurrentThreadId() == state->m_dwThreadId;
    LeaveCriticalSection(&state->m_StateLock);
    if (self) {
        if (socket != INVALID_SOCKET) closesocket(socket);
        return;
    }
    EnterCriticalSection(&state->m_LifecycleLock);
    Close();

    if (socket != INVALID_SOCKET && state->m_nType == SOCK_STREAM &&
        setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO,
                   reinterpret_cast<const char *>(&TCP_SEND_TIMEOUT_MS),
                   sizeof(TCP_SEND_TIMEOUT_MS)) == SOCKET_ERROR) {
        closesocket(socket);
        socket = INVALID_SOCKET;
    }

    EnterCriticalSection(&state->m_StateLock);
    state->m_Socket = socket;  //socket
    state->m_bStopping = false;
    state->m_pListener = pListener;  //listener

    if (pRemoteAddr != NULL) {
        state->m_RemoteAddr = *pRemoteAddr;  //remote address
    }

    if (state->m_Socket != INVALID_SOCKET) {
        state->m_bActive = true;
        state->m_hThread = (HANDLE)_beginthreadex(NULL, 0, ThreadProc, this, 0, &state->m_dwThreadId);
        if (state->m_hThread == NULL) {
            state->m_bActive = false;
            closesocket(state->m_Socket);
            state->m_Socket = INVALID_SOCKET;
            state->m_dwThreadId = 0;
        }
    }
    LeaveCriticalSection(&state->m_StateLock);
    LeaveCriticalSection(&state->m_LifecycleLock);
}

void CSocket::Close(void)
{
    std::shared_ptr<State> state = m_state;
    EnterCriticalSection(&state->m_StateLock);
    bool self = state->m_hThread != NULL && GetCurrentThreadId() == state->m_dwThreadId;
    // A callback may wait for a helper that closes its temporary view.
    // The pool joins the worker before reusing or destroying its slot.
    if (self || (m_bCallbackView && state->m_bInCallback)) {
        state->m_bStopping = true;
        if (state->m_Socket != INVALID_SOCKET) shutdown(state->m_Socket, SD_BOTH);
        LeaveCriticalSection(&state->m_StateLock);
        return;
    }
    LeaveCriticalSection(&state->m_StateLock);

    EnterCriticalSection(&state->m_LifecycleLock);
    EnterCriticalSection(&state->m_StateLock);
    SOCKET socket = state->m_Socket;
    HANDLE thread = state->m_hThread;
    state->m_bStopping = true;
    if (socket != INVALID_SOCKET) {
        shutdown(socket, SD_BOTH);
    }
    LeaveCriticalSection(&state->m_StateLock);
    if (socket != INVALID_SOCKET && state->m_nType == SOCK_DGRAM) {
        // Closing an unconnected datagram socket unblocks recvfrom. Serialize
        // it with Send so a recycled descriptor cannot be used for a reply.
        EnterCriticalSection(&state->m_StreamLock);
        EnterCriticalSection(&state->m_StateLock);
        closesocket(socket);
        state->m_Socket = INVALID_SOCKET;
        socket = INVALID_SOCKET;
        LeaveCriticalSection(&state->m_StateLock);
        LeaveCriticalSection(&state->m_StreamLock);
    }
    if (thread != NULL) WaitForSingleObject(thread, INFINITE);
    EnterCriticalSection(&state->m_StreamLock);
    EnterCriticalSection(&state->m_StateLock);
    if (socket != INVALID_SOCKET) closesocket(socket);
    state->m_Socket = INVALID_SOCKET;
    if (thread != NULL) CloseHandle(thread);
    state->m_hThread = NULL;
    state->m_dwThreadId = 0;
    state->m_bActive = false;
    LeaveCriticalSection(&state->m_StateLock);
    state->m_SocketStream.Reset();
    LeaveCriticalSection(&state->m_StreamLock);
    LeaveCriticalSection(&state->m_LifecycleLock);
}

bool CSocket::Send(void)
{
    std::shared_ptr<State> state = m_state;
    EnterCriticalSection(&state->m_StreamLock);
    EnterCriticalSection(&state->m_StateLock);
    SOCKET socket = state->m_Socket;
    sockaddr_in remote = state->m_RemoteAddr;
    bool blocked = state->m_bStopping || (state->m_bInCallback && GetCurrentThreadId() != state->m_dwThreadId);
    if (blocked) {
        state->m_nLastSendError = WSAEINPROGRESS;
        LeaveCriticalSection(&state->m_StateLock);
        LeaveCriticalSection(&state->m_StreamLock);
        return false;
    }
    LeaveCriticalSection(&state->m_StateLock);
    int error = socket == INVALID_SOCKET ? WSAENOTSOCK : 0;
    if (!state->m_SocketStream.Good()) error = WSAEMSGSIZE;
    unsigned int size = state->m_SocketStream.GetOutputSize();
    unsigned int sent = 0;
    if (!error && state->m_nType == SOCK_STREAM) {
        while (sent < size) {
            int n = send(socket, (const char *)state->m_SocketStream.GetOutput() + sent, size - sent, 0);
            if (n == SOCKET_ERROR) {
                error = WSAGetLastError();
                if (error == WSAEINTR) { error = 0; continue; }
                break;
            }
            if (n == 0) { error = WSAECONNRESET; break; }
            sent += n;
        }
    } else if (!error && state->m_nType == SOCK_DGRAM) {
        int n = sendto(socket, (const char *)state->m_SocketStream.GetOutput(), size, 0, (struct sockaddr *)&remote, sizeof(remote));
        if (n >= 0) sent = n;
        if (n == SOCKET_ERROR) error = WSAGetLastError();
        else if (sent != size) error = WSAEMSGSIZE;
    }
    if (!error && sent == size) {
        state->m_SocketStream.Reset();
    } else if (state->m_nType == SOCK_DGRAM && !blocked) {
        state->m_SocketStream.Reset();
    } else if (socket != INVALID_SOCKET && state->m_nType == SOCK_STREAM && !blocked) {
        shutdown(socket, SD_BOTH);
    }
    EnterCriticalSection(&state->m_StateLock);
    state->m_nLastSendError = error;
    LeaveCriticalSection(&state->m_StateLock);
    LeaveCriticalSection(&state->m_StreamLock);
    return error == 0 && sent == size;
}

int CSocket::GetLastSendError(void)
{
    std::shared_ptr<State> state = m_state;
    EnterCriticalSection(&state->m_StateLock);
    int error = state->m_nLastSendError;
    LeaveCriticalSection(&state->m_StateLock);
    return error;
}

bool CSocket::Active(void)
{
    std::shared_ptr<State> state = m_state;
    EnterCriticalSection(&state->m_StateLock);
    bool active = state->m_bActive;
    LeaveCriticalSection(&state->m_StateLock);
    return active;
}

char *CSocket::GetRemoteAddress(void)
{
    std::shared_ptr<State> state = m_state;
    EnterCriticalSection(&state->m_StateLock);
    in_addr remote = state->m_RemoteAddr.sin_addr;
    LeaveCriticalSection(&state->m_StateLock);
    char *address = inet_ntoa(remote);
    static char unknown[] = "0.0.0.0";
    return address ? address : unknown; // Winsock owns the returned per-thread buffer.
}

int CSocket::GetRemotePort(void)
{
    std::shared_ptr<State> state = m_state;
    EnterCriticalSection(&state->m_StateLock);
    int port = ntohs(state->m_RemoteAddr.sin_port);
    LeaveCriticalSection(&state->m_StateLock);
    return port;
}

IInputStream *CSocket::GetInputStream(void)
{
    std::shared_ptr<State> state = m_state;
    return &state->m_SocketStream;
}

IOutputStream *CSocket::GetOutputStream(void)
{
    std::shared_ptr<State> state = m_state;
    return &state->m_SocketStream;
}

void CSocket::Run(void)
{
    std::shared_ptr<State> state = m_state;
    EnterCriticalSection(&state->m_StateLock);
    SOCKET socket = state->m_Socket;
    LeaveCriticalSection(&state->m_StateLock);

    for (;;) {
        int nBytes;
        if (state->m_nType == SOCK_STREAM) {
            unsigned char *input = state->m_SocketStream.GetInput();
            // Share one deadline across the header and every fragment of a record.
            ULONGLONG deadline = GetTickCount64() + TCP_RECORD_TIMEOUT_MS;
            unsigned int total = 0;
            bool last = false;
            bool valid = true;

            // Reserve a record marker for CRPCServer, which expects it in the input.
            while (!last) {
                unsigned char marker[4];
                if (!ReceiveExact(socket, marker, sizeof(marker), deadline)) {
                    valid = false;
                    break;
                }
                last = (marker[0] & 0x80) != 0;
                unsigned long length = ((unsigned long)(marker[0] & 0x7f) << 24) |
                    ((unsigned long)marker[1] << 16) | ((unsigned long)marker[2] << 8) | marker[3];
                unsigned int capacity = state->m_SocketStream.GetBufferSize();
                if (capacity < 4 || total > capacity - 4 ||
                    length > capacity - 4 - total ||
                    !ReceiveExact(socket, input + 4 + total, length, deadline)) {
                    valid = false;
                    break;
                }
                total += length;
            }
            // Only XID, message type and RPC version precede version negotiation.
            if (!valid || total < 12 || total > 0x7fffffffUL) {
                break;
            }
            input[0] = (unsigned char)(0x80 | (total >> 24));
            input[1] = (unsigned char)(total >> 16);
            input[2] = (unsigned char)(total >> 8);
            input[3] = (unsigned char)total;
            nBytes = total + 4;
        } else if (state->m_nType == SOCK_DGRAM) {
            sockaddr_in remote;
            int nSize = sizeof(remote);
            nBytes = recvfrom(socket, (char *)state->m_SocketStream.GetInput(), state->m_SocketStream.GetBufferSize(), 0, (struct sockaddr *)&remote, &nSize);
            if (nBytes > 0) {
                EnterCriticalSection(&state->m_StateLock);
                state->m_RemoteAddr = remote;
                LeaveCriticalSection(&state->m_StateLock);
            }
        } else {
            break;
        }

        if (nBytes > 0) {
            EnterCriticalSection(&state->m_StreamLock);
            EnterCriticalSection(&state->m_StateLock);
            bool stopping = state->m_bStopping;
            bool poolOwned = state->m_bPoolOwned;
            state->m_bInCallback = !stopping;
            LeaveCriticalSection(&state->m_StateLock);
            if (stopping) {
                LeaveCriticalSection(&state->m_StreamLock);
                break;
            }
            state->m_SocketStream.SetInputSize(nBytes);  //bytes received
            LeaveCriticalSection(&state->m_StreamLock);

            if (state->m_pListener != NULL) {
                if (poolOwned) {
                    // The view may be deleted by the callback without deleting
                    // the pool-owned CSocket or invalidating the pool entry.
                    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
                    CSocket *view = new CSocket(state, alive);
                    state->m_pListener->SocketReceived(view);
                    if (*alive) {
                        view->m_bDetachView = true;
                        delete view;
                    }
                } else {
                    state->m_pListener->SocketReceived(this);
                }
            }
            EnterCriticalSection(&state->m_StateLock);
            state->m_bInCallback = false;
            stopping = state->m_bStopping;
            LeaveCriticalSection(&state->m_StateLock);
            if (stopping) break;
        } else {
            break;
        }
    }

    EnterCriticalSection(&state->m_StateLock);
    if (state->m_nType == SOCK_STREAM && state->m_Socket != INVALID_SOCKET) {
        shutdown(state->m_Socket, SD_BOTH);
    }
    state->m_bActive = false;
    LeaveCriticalSection(&state->m_StateLock);
}
