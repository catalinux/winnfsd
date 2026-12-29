#ifndef _PORTMAPPROG_H_
#define _PORTMAPPROG_H_

#include "RPCProg.h"
#include <map>
#include <mutex>

class CPortmapProg : public CRPCProg
{
    public:
    void Set(unsigned long program, unsigned long version, unsigned long port);
    int Process(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam);

    protected:
    IInputStream *m_pInStream;
    IOutputStream *m_pOutStream;

    void ProcedureNOIMP(void);
    void ProcedureNULL(void);
    void ProcedureSET(void);
    void ProcedureUNSET(void);
    void ProcedureGETPORT(void);
    void ProcedureDUMP(void);
    void ProcedureCALLIT(void);

    private:
    // Both transports listen on the same port for each program/version.
    std::map<std::pair<unsigned long, unsigned long>, unsigned long> m_ports;
    std::mutex m_mutex;
    ProcessParam *m_pParam;
    int m_nResult;

    void Write(unsigned long prog, unsigned long vers, unsigned long proto, unsigned long port);
};

#endif
