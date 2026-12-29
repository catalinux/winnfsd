#ifndef _MOUNTPROG_H_
#define _MOUNTPROG_H_

#include "RPCProg.h"
#include <array>
#include <map>
#include <set>
#include <string>
#include <mutex>
#include <vector>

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
    using PathFileStamp = std::array<long long, 4>;
    PathFileStamp m_pathFileStamp = {};
    bool m_haveStamp = false;
    std::vector<std::string> m_pendingPaths;
    bool RefreshPaths(bool force);
    bool TryExport(const char *path, const char *alias, bool &retry);
    bool ExportLine(const std::string &line, bool &retry);
};

#endif
