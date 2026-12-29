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

static constexpr unsigned long kRpcVersion = 2;
static constexpr unsigned long RPC_MISMATCH = 0;

enum
{
    SUCCESS = 0,
    PROG_UNAVAIL = 1,
    PROG_MISMATCH = 2,
    PROC_UNAVAIL = 3,
    GARBAGE_ARGS = 4,
    SYSTEM_ERR = 5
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
}

void CRPCServer::Set(int nProg, CRPCProg *pRPCProg)
{
    if (nProg < MIN_PROG_NUM || nProg >= MIN_PROG_NUM + PROG_NUM) return;
    std::lock_guard<std::shared_timed_mutex> lock(m_programs);
    m_pProgTable[nProg - MIN_PROG_NUM] = pRPCProg;  //set program handler
}

void CRPCServer::SetLogOn(bool bLogOn)
{
    int i;

    std::lock_guard<std::shared_timed_mutex> lock(m_programs);
    for (i = 0; i < PROG_NUM; i++) {
        if (m_pProgTable[i] != NULL) {
            m_pProgTable[i]->SetLogOn(bLogOn);
        }
    }
}

void CRPCServer::SocketReceived(CSocket *pSocket)
{
    IInputStream *pInStream = pSocket->GetInputStream();
    if (pInStream->GetSize() == 0) return;

    // The receive loop delivers exactly one RPC record or datagram per callback.
    Process(pSocket->GetType(), pInStream, pSocket->GetOutputStream(), pSocket->GetRemoteAddress());

    // The response buffer belongs to this socket. Sending can block on the peer.
    pSocket->Send();
}

int CRPCServer::Process(int nType, IInputStream *pInStream, IOutputStream *pOutStream, char *pRemoteAddr)
{
    std::shared_lock<std::shared_timed_mutex> lock(m_programs);
    RPC_HEADER header = {};
    ProcessParam param;
    int nResult;

    nResult = PRC_OK;

    if (nType == SOCK_STREAM) {
        if (pInStream->Read(&header.header) != sizeof(header.header)) nResult = PRC_FAIL;
    }    

    if (pInStream->Read(&header.XID) != sizeof(header.XID) ||
        pInStream->Read(&header.msg) != sizeof(header.msg) ||
        pInStream->Read(&header.rpcvers) != sizeof(header.rpcvers) ||
        header.msg != CALL) nResult = PRC_FAIL;

    // The rest of the CALL header is defined by the RPC version.
    const bool mismatch = nResult == PRC_OK && header.rpcvers != kRpcVersion;
    if (!mismatch && (pInStream->Read(&header.prog) != sizeof(header.prog) ||
        pInStream->Read(&header.vers) != sizeof(header.vers) ||
        pInStream->Read(&header.proc) != sizeof(header.proc) ||
        pInStream->Read(&header.cred.flavor) != sizeof(header.cred.flavor) ||
        pInStream->Read(&header.cred.length) != sizeof(header.cred.length) ||
        pInStream->Skip(header.cred.length) != header.cred.length ||
        pInStream->Read(&header.verf.flavor) != sizeof(header.verf.flavor) ||
        pInStream->Read(&header.verf.length) != sizeof(header.verf.length) ||
        pInStream->Skip(header.verf.length) != header.verf.length)) {
        nResult = PRC_FAIL;
    }

    // Each callback owns one record. Keep the XID when replacing an oversized reply.
    auto writeHeader = [&] {
        if (nType == SOCK_STREAM) pOutStream->Write(0); // record marker filled below
        pOutStream->Write(header.XID);
        pOutStream->Write(REPLY);
        if (!mismatch) {
            pOutStream->Write(MSG_ACCEPTED);
            pOutStream->Write(0); // AUTH_NONE reply verifier
            pOutStream->Write(0);
        }
    };
    writeHeader();

    if (mismatch) {
        pOutStream->Write(MSG_DENIED);
        pOutStream->Write(RPC_MISMATCH);
        pOutStream->Write(kRpcVersion);
        pOutStream->Write(kRpcVersion);
    } else if (nResult == PRC_FAIL) { //input data is truncated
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
        param.datagram = nType == SOCK_DGRAM;
#ifdef WINNFSD_RPC_TEST
        extern void NfsTestRetryDelay(unsigned);
        param.retryDelay = NfsTestRetryDelay;
#endif
        nResult = m_pProgTable[header.prog - MIN_PROG_NUM]->Process(pInStream, pOutStream, &param);  //process rest input data by program

        if (nResult == PRC_PROG_MISMATCH) {
            pOutStream->Seek(-4, SEEK_CUR);
            pOutStream->Write(PROG_MISMATCH);
            pOutStream->Write(param.minVersion);
            pOutStream->Write(param.maxVersion);
        } else if (nResult == PRC_NOTIMP) { //procedure is not implemented
            pOutStream->Seek(-4, SEEK_CUR);
            pOutStream->Write(PROC_UNAVAIL);
        } else if (nResult == PRC_FAIL) { //input data is truncated
            pOutStream->Seek(-4, SEEK_CUR);
            pOutStream->Write(GARBAGE_ARGS);
        }
    }

    constexpr int maxUdpPayload = 65535 - 20 - 8; // IPv4 and UDP headers
    if (!pOutStream->Good() || (nType == SOCK_DGRAM && pOutStream->GetPosition() > maxUdpPayload)) {
        pOutStream->Reset();
        writeHeader();
        pOutStream->Write(SYSTEM_ERR);
        nResult = PRC_SYSTEM_ERR;
    }

    if (nType == SOCK_STREAM) {
        const int nSize = pOutStream->GetPosition();
        pOutStream->Seek(0, SEEK_SET);
        header.header = 0x80000000 + nSize - 4;
        pOutStream->Write(header.header);  //update header
    }

    return nResult;
}
