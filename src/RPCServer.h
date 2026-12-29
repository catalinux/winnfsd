#ifndef _RPCSERVER_H_
#define _RPCSERVER_H_

#include "SocketListener.h"
#include "Socket.h"
#include "RPCProg.h"
#include <windows.h>
#include <mutex>
#include <shared_mutex>

#define PROG_NUM 10

class CRPCServer : public ISocketListener
{
    public:
    CRPCServer();
    virtual ~CRPCServer() = default;
    void Set(int nProg, CRPCProg *pRPCProg);
    void SetLogOn(bool bLogOn);
    void SocketReceived(CSocket *pSocket);

    protected:
    CRPCProg *m_pProgTable[PROG_NUM];
    // A registration and its logging configuration stay valid for all in-flight calls.
    std::shared_timed_mutex m_programs;

    int Process(int nType, IInputStream *pInStream, IOutputStream *pOutStream, char *pRemoteAddr);
};

#endif
