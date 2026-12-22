#include "RPCServer.h"
#include "ServerSocket.h"
#include <stdio.h>

#define MIN_PROG_NUM 100000
enum
{
    CALL = 0,
    REPLY = 1
};

enum
{
    MSG_ACCEPTED = 0,
    MSG_DENIED = 1
};

enum
{
    SUCCESS = 0,
    PROG_UNAVAIL = 1,
    PROG_MISMATCH = 2,
    PROC_UNAVAIL = 3,
    GARBAGE_ARGS = 4
};

typedef struct
{
    unsigned long flavor;
    unsigned long length;
} OPAQUE_AUTH;

typedef struct
{
    unsigned long header;
    unsigned long XID;
    unsigned long msg;
    unsigned long rpcvers;
    unsigned long prog;
    unsigned long vers;
    unsigned long proc;
    OPAQUE_AUTH cred;
    OPAQUE_AUTH verf;
} RPC_HEADER;

CRPCServer::CRPCServer()
{
    int i;

    for (i = 0; i < PROG_NUM; i++) {
        m_pProgTable[i] = NULL;
    }
        
    m_hMutex = CreateMutex(NULL, false, NULL);
}

CRPCServer::~CRPCServer()
{
    CloseHandle(m_hMutex);
}

void CRPCServer::Set(int nProg, CRPCProg *pRPCProg)
{
    if (nProg < MIN_PROG_NUM || nProg >= MIN_PROG_NUM + PROG_NUM) return;
    WaitForSingleObject(m_hMutex, INFINITE);
    m_pProgTable[nProg - MIN_PROG_NUM] = pRPCProg;  //set program handler
    ReleaseMutex(m_hMutex);
}

void CRPCServer::SetLogOn(bool bLogOn)
{
    int i;

    WaitForSingleObject(m_hMutex, INFINITE);
    for (i = 0; i < PROG_NUM; i++) {
        if (m_pProgTable[i] != NULL) {
            m_pProgTable[i]->SetLogOn(bLogOn);
        }
    }
    ReleaseMutex(m_hMutex);
}

void CRPCServer::SocketReceived(CSocket *pSocket)
{
    IInputStream *pInStream = pSocket->GetInputStream();
    if (pInStream->GetSize() == 0) return;

    // The receive loop delivers exactly one RPC record or datagram per callback.
    WaitForSingleObject(m_hMutex, INFINITE);
    Process(pSocket->GetType(), pInStream, pSocket->GetOutputStream(), pSocket->GetRemoteAddress());
    ReleaseMutex(m_hMutex);

    // The response buffer belongs to this socket. Sending can block on the peer.
    pSocket->Send();
}

int CRPCServer::Process(int nType, IInputStream *pInStream, IOutputStream *pOutStream, char *pRemoteAddr)
{
    RPC_HEADER header = {};
    int nPos, nSize;
    ProcessParam param;
    int nResult;

    nResult = PRC_OK;

    if (nType == SOCK_STREAM) {
        if (pInStream->Read(&header.header) != sizeof(header.header)) nResult = PRC_FAIL;
    }    

    if (pInStream->Read(&header.XID) != sizeof(header.XID) ||
        pInStream->Read(&header.msg) != sizeof(header.msg) ||
        pInStream->Read(&header.rpcvers) != sizeof(header.rpcvers) ||
        pInStream->Read(&header.prog) != sizeof(header.prog) ||
        pInStream->Read(&header.vers) != sizeof(header.vers) ||
        pInStream->Read(&header.proc) != sizeof(header.proc) ||
        pInStream->Read(&header.cred.flavor) != sizeof(header.cred.flavor) ||
        pInStream->Read(&header.cred.length) != sizeof(header.cred.length) ||
        pInStream->Skip(header.cred.length) != header.cred.length ||
        pInStream->Read(&header.verf.flavor) != sizeof(header.verf.flavor)) nResult = PRC_FAIL;

    if (pInStream->Read(&header.verf.length) < sizeof(header.verf.length)) {
        nResult = PRC_FAIL;
    }
        
    if (pInStream->Skip(header.verf.length) < header.verf.length) {
        nResult = PRC_FAIL;
    }      

    if (nType == SOCK_STREAM) {
        nPos = pOutStream->GetPosition();  //remember current position
        pOutStream->Write(header.header);  //this value will be updated later
    }

    pOutStream->Write(header.XID);
    pOutStream->Write(REPLY);
    pOutStream->Write(MSG_ACCEPTED);
    pOutStream->Write(header.verf.flavor);
    pOutStream->Write(header.verf.length);

    if (nResult == PRC_FAIL) { //input data is truncated
        pOutStream->Write(GARBAGE_ARGS);
    } else if (header.prog < MIN_PROG_NUM || header.prog >= MIN_PROG_NUM + PROG_NUM) { //program is unavailable
        pOutStream->Write(PROG_UNAVAIL);
    } else if (m_pProgTable[header.prog - MIN_PROG_NUM] == NULL) { //program is unavailable
        pOutStream->Write(PROG_UNAVAIL);
    } else {
        pOutStream->Write(SUCCESS);  //this value may be modified later if process failed
        param.nVersion = header.vers;
        param.nProc = header.proc;
        param.pRemoteAddr = pRemoteAddr;
        nResult = m_pProgTable[header.prog - MIN_PROG_NUM]->Process(pInStream, pOutStream, &param);  //process rest input data by program

        if (nResult == PRC_NOTIMP) { //procedure is not implemented
            pOutStream->Seek(-4, SEEK_CUR);
            pOutStream->Write(PROC_UNAVAIL);
        } else if (nResult == PRC_FAIL) { //input data is truncated
            pOutStream->Seek(-4, SEEK_CUR);
            pOutStream->Write(GARBAGE_ARGS);
        }
    }

    if (nType == SOCK_STREAM) {
        nSize = pOutStream->GetPosition();  //remember current position
        pOutStream->Seek(nPos, SEEK_SET);  //seek to the position of head
        header.header = 0x80000000 + nSize - nPos - 4;  //size of output data
        pOutStream->Write(header.header);  //update header
    }

    return nResult;
}
