#include "PortmapProg.h"

enum
{
    MAPPROC_NULL = 0,
    MAPPROC_SET = 1,
    MAPPROC_UNSET = 2,
    MAPPROC_GETPORT = 3,
    MAPPROC_DUMP = 4,
    MAPPROC_CALLIT = 5
};

enum
{
    IPPROTO_TCP = 6,
    IPPROTO_UDP = 17
};

typedef void (CPortmapProg::*PPROC)(void);

void CPortmapProg::Set(unsigned long program, unsigned long version, unsigned long port)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_ports[{program, version}] = port;
}

int CPortmapProg::Process(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam)
{
    if (pParam->nVersion != 2) {
        pParam->minVersion = pParam->maxVersion = 2;
        return PRC_PROG_MISMATCH;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    static PPROC pf[] = {
        &CPortmapProg::ProcedureNULL, &CPortmapProg::ProcedureSET, &CPortmapProg::ProcedureUNSET,
        &CPortmapProg::ProcedureGETPORT, &CPortmapProg::ProcedureDUMP, &CPortmapProg::ProcedureCALLIT
    };

    PrintLog("PORTMAP ");

    if (pParam->nProc >= sizeof(pf) / sizeof(PPROC)) {
        ProcedureNOIMP();
        PrintLog("\n");
        return PRC_NOTIMP;
    }

    m_pInStream = pInStream;
    m_pOutStream = pOutStream;
    m_pParam = pParam;
    m_nResult = PRC_OK;
    (this->*pf[pParam->nProc])();
    PrintLog("\n");

    return m_nResult;
}

void CPortmapProg::ProcedureNOIMP(void)
{
    PrintLog("NOIMP");
    m_nResult = PRC_NOTIMP;
}

void CPortmapProg::ProcedureNULL(void)
{
    PrintLog("NULL");
}

void CPortmapProg::ProcedureSET(void)
{
    PrintLog("SET - NOIMP");
    m_nResult = PRC_NOTIMP;
}

void CPortmapProg::ProcedureUNSET(void)
{
    PrintLog("UNSET - NOIMP");
    m_nResult = PRC_NOTIMP;
}

void CPortmapProg::ProcedureGETPORT(void)
{
    PrintLog("GETPORT");
    unsigned long program, version, protocol, ignored;
    if (m_pInStream->Read(&program) != 4 || m_pInStream->Read(&version) != 4 ||
        m_pInStream->Read(&protocol) != 4 || m_pInStream->Read(&ignored) != 4) {
        m_nResult = PRC_FAIL;
        return;
    }
    const auto entry = m_ports.find({program, version});
    const bool supported = protocol == IPPROTO_TCP || protocol == IPPROTO_UDP;
    const unsigned long port = supported && entry != m_ports.end() ? entry->second : 0;
    PrintLog(" %lu %lu", program, port);
    m_pOutStream->Write(port);
}

void CPortmapProg::ProcedureDUMP(void)
{
    PrintLog("DUMP");

    for (const auto &entry : m_ports) {
        Write(entry.first.first, entry.first.second, IPPROTO_TCP, entry.second);
        Write(entry.first.first, entry.first.second, IPPROTO_UDP, entry.second);
    }

    m_pOutStream->Write(0);
}

void CPortmapProg::ProcedureCALLIT(void)
{
    PrintLog("CALLIT - NOIMP");
    m_nResult = PRC_NOTIMP;
}

void CPortmapProg::Write(unsigned long prog, unsigned long vers, unsigned long proto, unsigned long port)
{
    m_pOutStream->Write(1);
    m_pOutStream->Write(prog);
    m_pOutStream->Write(vers);
    m_pOutStream->Write(proto);
    m_pOutStream->Write(port);
}
