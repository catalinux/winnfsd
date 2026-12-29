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

    private:
    void ProcedureMNT(IInputStream &in, IOutputStream &out, const ProcessParam &param);
    void ProcedureDUMP(IOutputStream &out);
    void ProcedureUMNT(IInputStream &in, const char *client);
    void ProcedureUMNTALL(const char *client);
    void ProcedureEXPORT(IOutputStream &out);

    // Keep mount records and published aliases available during filesystem I/O.
    std::mutex m_mutex;
    Mounts m_mounts;
    std::map<std::string, std::string> m_PathMap;
    bool ResolveMountPath(const std::string &requested, std::string &target);

    // Only path-file operations serialize. They may take m_mutex to publish an alias.
    std::mutex m_refreshMutex;
    char *m_pPathFile;
    using PathFileStamp = std::array<long long, 4>;
    PathFileStamp m_pathFileStamp = {};
    bool m_haveStamp = false;
    std::vector<std::string> m_pendingPaths;
    bool RefreshPaths(bool force);
    bool TryExport(const char *path, const char *alias, bool &retry);
    bool ExportLine(const std::string &line, bool &retry);
};

#endif
