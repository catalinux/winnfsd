#include "NFSProg.h"

void CNFSProg::SetUserID(unsigned int nUID, unsigned int nGID)
{
    m_nfs3.SetUserID(nUID, nGID);
}

int CNFSProg::Process(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam)
{
    constexpr unsigned version = 3;
    if (pParam->nVersion == version) {
        return m_nfs3.Process(pInStream, pOutStream, pParam);
    } else {
        PrintLog("Client requested NFS version %u which isn't supported.\n", pParam->nVersion);
        pParam->minVersion = pParam->maxVersion = version;
        return PRC_PROG_MISMATCH;
    }
}

void CNFSProg::SetLogOn(bool bLogOn)
{
    CRPCProg::SetLogOn(bLogOn);

    m_nfs3.SetLogOn(bLogOn);
}
