#ifndef _RPCPROG_H_
#define _RPCPROG_H_

#include "InputStream.h"
#include "OutputStream.h"
#include <functional>

/* The maximum number of bytes in a pathname argument. */
#define MAXPATHLEN 1024

/* The maximum number of bytes in a file name argument. */
#define MAXNAMELEN 255

/* The size in bytes of the opaque file handle. */
#define FHSIZE 32
#define NFS3_FHSIZE 64

enum
{
    PRC_OK,
    PRC_FAIL,
    PRC_NOTIMP,
    PRC_PROG_MISMATCH,
    PRC_SYSTEM_ERR
};

struct ProcessParam
{
    unsigned int nVersion;
    unsigned int nProc;
    char *pRemoteAddr;
    // NFS RENAME releases the namespace lock while waiting to retry.
    std::function<void(unsigned)> retryDelay;
    bool datagram = false;
    // Returned by the program only for PRC_PROG_MISMATCH.
    unsigned int minVersion = 0, maxVersion = 0;
};

class CRPCProg
{
    public:
    CRPCProg();
    virtual ~CRPCProg();
    virtual int Process(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam) = 0;
    virtual void SetLogOn(bool bLogOn);

    protected:
    bool m_bLogOn;
    virtual int PrintLog(const char *format, ...);
};

#endif
