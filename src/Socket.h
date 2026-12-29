#ifndef _SOCKET_H_
#define _SOCKET_H_

#include "SocketListener.h"
#include "SocketStream.h"
#include <winsock.h>
#include <memory>

extern unsigned long g_listenAddress; // IPv4 in network byte order

class CSocket
{
    public:
    CSocket(int nType);
    virtual ~CSocket();
    int GetType(void);
    void Open(SOCKET socket, ISocketListener *pListener, struct sockaddr_in *pRemoteAddr = NULL);
    // The pool owns this object. Its listener receives a temporary session view,
    // valid only during the callback; deleting the view closes that session.
    void SetPoolOwned(void);
    void Close(void);
    bool Send(void);
    int GetLastSendError(void);
    bool Active(void);
    char *GetRemoteAddress(void);
    int GetRemotePort(void);
    // Stream pointers are valid only during the listener callback.
    IInputStream *GetInputStream(void);
    IOutputStream *GetOutputStream(void);
    void Run(void);

    private:
    struct State;
    std::shared_ptr<State> m_state;
    std::shared_ptr<bool> m_viewAlive;
    bool m_bCallbackView, m_bDetachView;
    CSocket(std::shared_ptr<State> state, std::shared_ptr<bool> viewAlive);
    CSocket(const CSocket &);
    CSocket &operator=(const CSocket &);
};

#endif
