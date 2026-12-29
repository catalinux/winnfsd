#ifndef _MOUNTPROG_H_
#define _MOUNTPROG_H_

#include "RPCProg.h"
#include <map>
#include <set>
#include <string>
#include <mutex>

enum pathFormats
{
	FORMAT_PATH = 1,
	FORMAT_PATHALIAS = 2
};

class CMountProg : public CRPCProg
{
    public:
    CMountProg();
    virtual ~CMountProg();
	bool SetPathFile(const char *file);
    bool Export(const char *path, const char *pathAlias);
	bool Refresh();
    using Mounts = std::set<std::pair<std::string, std::string>>;
    Mounts GetMounts();
    size_t GetMountNumber();
    int Process(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam);
	char *FormatPath(const char *pPath, pathFormats format);

    protected:
	char *m_pPathFile;
	std::map<std::string, std::string> m_PathMap;
    IInputStream *m_pInStream;
    IOutputStream *m_pOutStream;

    void ProcedureNULL(void);
    void ProcedureMNT(void);
    void ProcedureDUMP(void);
    void ProcedureUMNT(void);
    void ProcedureUMNTALL(void);
    void ProcedureEXPORT(void);
    void ProcedureNOIMP(void);

    private:
    ProcessParam *m_pParam;
    int m_nResult;
	std::recursive_mutex m_mutex;
    Mounts m_mounts;
    bool ReadMountName(std::string &requested);
    bool ResolveMountPath(const std::string &requested, std::string &target);
    void WriteString(const std::string &value);
	bool ReadPathsFromFile(const char* sFileName);
};

#endif
