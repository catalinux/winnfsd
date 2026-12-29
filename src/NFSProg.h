#ifndef _NFSPROG_H_
#define _NFSPROG_H_

#include "RPCProg.h"
#include "NFS3Prog.h"

class CNFSProg : public CRPCProg
{
    public:
    void SetUserID(unsigned int nUID, unsigned int nGID);
    int Process(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam);
    void SetLogOn(bool bLogOn);

    private:
    CNFS3Prog m_nfs3;
};

#endif
