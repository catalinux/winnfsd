#include "ServerSocket.h"
#include <process.h>
#include <assert.h>
#ifndef SD_BOTH
#define SD_BOTH 2
#endif

static unsigned int __stdcall ThreadProc(void *lpParameter)
{
    ((CServerSocket *)lpParameter)->Run();

    return 0;
}

CServerSocket::CServerSocket()
{
    m_nPort = 0;
    m_bClosed = true;
    m_pListener = NULL;
    m_pSockets = NULL;
    m_ServerSocket = INVALID_SOCKET;
    m_hThread = NULL;
    m_nMaxNum = 0;
}

CServerSocket::~CServerSocket()
{
    Close();
}

void CServerSocket::SetListener(ISocketListener *pListener)
{
    m_pListener = pListener;
}

bool CServerSocket::Open(int nPort, int nMaxNum)
{
    struct sockaddr_in localAddr;
    int i;
    unsigned int id;

    Close();
    if (nMaxNum <= 0 || nPort < 0 || nPort > 65535) return false;

    m_nPort = nPort;
    m_nMaxNum = nMaxNum;  //max number of concurrent clients
    m_ServerSocket = socket(AF_INET, SOCK_STREAM, 0);

    if (m_ServerSocket == INVALID_SOCKET) {
        return false;
    }

    memset(&localAddr, 0, sizeof(localAddr));
    localAddr.sin_family = AF_INET;
    localAddr.sin_port = htons(static_cast<u_short>(m_nPort));
	localAddr.sin_addr.s_addr = g_sInAddr ? inet_addr(g_sInAddr) : INADDR_ANY;
	if (localAddr.sin_addr.s_addr == INADDR_NONE) {
		localAddr.sin_addr.s_addr = INADDR_ANY;
	}

    if (bind(m_ServerSocket, (struct sockaddr *)&localAddr, sizeof(localAddr)) == SOCKET_ERROR)	{
        closesocket(m_ServerSocket);
        m_ServerSocket = INVALID_SOCKET;

        return false;
    }

    // A reconnect burst can fill the pending queue before the accept thread
    // runs again. Keep the active worker limit independent of that queue.
    constexpr int minBacklog = 64;
    const int backlog = m_nMaxNum < minBacklog ? minBacklog : m_nMaxNum;
    if (listen(m_ServerSocket, backlog) == SOCKET_ERROR) {
        closesocket(m_ServerSocket);
        m_ServerSocket = INVALID_SOCKET;

        return false;
    }

    m_pSockets = new CSocket *[m_nMaxNum];

    for (i = 0; i < m_nMaxNum; i++) {
        m_pSockets[i] = new CSocket(SOCK_STREAM);
        m_pSockets[i]->SetPoolOwned();
    }

    InterlockedExchange(&m_bClosed, FALSE);
    m_hThread = (HANDLE)_beginthreadex(NULL, 0, ThreadProc, this, 0, &id);  //begin thread

    if (m_hThread == NULL) {
        Close();
        return false;
    }

    return true;
}

void CServerSocket::Close(void)
{
    int i;

    if (InterlockedExchange(&m_bClosed, TRUE)) {
        return;
    }
    shutdown(m_ServerSocket, SD_BOTH);
    closesocket(m_ServerSocket);

    if (m_hThread != NULL) {
        WaitForSingleObject(m_hThread, INFINITE);
        CloseHandle(m_hThread);
        m_hThread = NULL;
    }

    if (m_pSockets != NULL) {
        for (i = 0; i < m_nMaxNum; i++) {
            delete m_pSockets[i];
        }

        delete[] m_pSockets;
        m_pSockets = NULL;
    }
    m_ServerSocket = INVALID_SOCKET;
}

int CServerSocket::GetPort(void)
{
    return m_nPort;
}

void CServerSocket::Run(void)
{
    int i, nSize;
    struct sockaddr_in remoteAddr;
    SOCKET socket;

    while (!InterlockedCompareExchange(&m_bClosed, 0, 0)) {
        nSize = sizeof(remoteAddr);
#ifdef WINNFSD_RACE_TEST
        extern SOCKET TestAccept(SOCKET, sockaddr *, int *);
        socket = TestAccept(m_ServerSocket, (sockaddr *)&remoteAddr, &nSize);
#else
        socket = accept(m_ServerSocket, (sockaddr *)&remoteAddr, &nSize);
#endif

        if (socket != INVALID_SOCKET) {
            for (i = 0; i < m_nMaxNum; i++) {
                if (!m_pSockets[i]->Active()) { //find an inactive CSocket
                    m_pSockets[i]->Open(socket, m_pListener, &remoteAddr);  //receive input data
                    break;
                }
            }
            if (i == m_nMaxNum) closesocket(socket);
        } else {
            int error = WSAGetLastError();
            if (InterlockedCompareExchange(&m_bClosed, 0, 0)) break;
            // A queued connection may disappear before accept completes.
            if (error == WSAECONNRESET || error == WSAECONNABORTED || error == WSAEINTR)
                continue;
            if (error == WSAENOBUFS || error == WSAEMFILE) {
                Sleep(100);
                continue;
            }
            break;
        }
    }
}
