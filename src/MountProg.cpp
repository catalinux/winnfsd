#include "MountProg.h"
#include "FileTable.h"
#include "conv.h"
#include <string.h>
#include <map>
#include <fstream>
#include <string>
#include <direct.h>
#include <windows.h>
#include <algorithm>
#include <vector>

enum
{
    MOUNTPROC_NULL = 0,
    MOUNTPROC_MNT = 1,
    MOUNTPROC_DUMP = 2,
    MOUNTPROC_UMNT = 3,
    MOUNTPROC_UMNTALL = 4,
    MOUNTPROC_EXPORT = 5
};

enum
{
    MNT_OK = 0,
    MNTERR_PERM = 1,
    MNTERR_NOENT = 2,
    MNTERR_IO = 5,
    MNTERR_ACCESS = 13,
    MNTERR_NOTDIR = 20,
    MNTERR_INVAL = 22
};

typedef void (CMountProg::*PPROC)(void);

static bool FinalDirectoryPath(const std::string &path, std::string &result)
{
    HANDLE handle = CreateFileA(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (handle == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(handle);
        return false;
    }
    std::vector<char> buffer(32768);
    DWORD length = GetFinalPathNameByHandleA(handle, &buffer[0], (DWORD)buffer.size(), FILE_NAME_NORMALIZED);
    CloseHandle(handle);
    if (!length || length >= buffer.size()) return false;
    result.assign(&buffer[0], length);
    while (result.size() > 7 && EndsInPathSeparator(result)) result.pop_back();
    return true;
}

CMountProg::CMountProg() : CRPCProg()
{
    m_pPathFile = NULL;
}

CMountProg::~CMountProg()
{
    free(m_pPathFile);
}

bool CMountProg::SetPathFile(const char *file)
{
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
	char *formattedFile = FormatPath(file, FORMAT_PATH);

	if (!formattedFile) {
		return false;
	}

	std::ifstream pathFile(formattedFile);

	if (pathFile.good()) {
		pathFile.close();
		if (m_pPathFile) {
			free(m_pPathFile);
		}
		m_pPathFile = formattedFile;
        m_haveStamp = false;
        m_pendingPaths.clear();
		return true;
	}

	pathFile.close();
	free(formattedFile);
	return false;
}

// Apply the same alias rules to configuration and to incoming MOUNT paths.
static bool NormalizeMountPath(std::string &path)
{
    if (path.size() > MAXPATHLEN ||
        !MultiByteToWideChar(GetACP(), MB_ERR_INVALID_CHARS, path.c_str(), -1, NULL, 0)) return false;
    NormalizeMountSeparators(path);
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    if (path.empty() || path[0] != '/') return false;
    for (size_t start = 1; start < path.size();) {
        const size_t end = path.find('/', start);
        const auto component = path.substr(start, end - start);
        if (component == "." || component == ".." || component.find(':') != std::string::npos) return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

bool CMountProg::Export(const char *path, const char *pathAlias)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    bool retry;
    return TryExport(path, pathAlias, retry);
}

bool CMountProg::TryExport(const char *path, const char *pathAlias, bool &retry)
{
    retry = false;
    char *formatted = FormatPath(path, FORMAT_PATH);
    if (!formatted) return false;
    const std::string source(formatted);
    free(formatted);

    std::string alias;
    if (pathAlias) {
        char *name = FormatPath(pathAlias, FORMAT_PATHALIAS);
        if (!name) return false;
        alias = name;
        free(name);
    } else {
        // FormatPath expands drive paths (including ".") to \\?\C:\...
        alias = source;
        if (_strnicmp(alias.c_str(), "\\\\?\\UNC\\", 8) == 0) alias.replace(0, 8, "//");
        else if (alias.compare(0, 4, "\\\\?\\") == 0) alias = "/" + alias.substr(4, 1) + alias.substr(6);
    }
    if (!NormalizeMountPath(alias)) return false;
    const auto existing = m_PathMap.find(alias);
    if (existing != m_PathMap.end()) return existing->second == source;

    std::string resolved;
    if (!FinalDirectoryPath(source, resolved)) {
        retry = true;
        return false;
    }
    if (resolved.size() > MAXPATHLEN) return false;
    m_PathMap.emplace(alias, source);
    printf("Path #%zu is: %s, path alias is: %s\n", m_PathMap.size(), path, alias.c_str());
    return true;
}

bool CMountProg::Refresh()
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return RefreshPaths(true);
}

size_t CMountProg::GetMountNumber()
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_mounts.size();
}

CMountProg::Mounts CMountProg::GetMounts()
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_mounts;
}

int CMountProg::Process(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam)
{
    if (pParam->nVersion != 1 && pParam->nVersion != 3) {
        pParam->minVersion = 1;
        pParam->maxVersion = 3;
        return PRC_PROG_MISMATCH;
    }
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
    static PPROC pf[] = { &CMountProg::ProcedureNULL, &CMountProg::ProcedureMNT, &CMountProg::ProcedureDUMP,
                          &CMountProg::ProcedureUMNT, &CMountProg::ProcedureUMNTALL, &CMountProg::ProcedureEXPORT };

    PrintLog("MOUNT ");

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

void CMountProg::ProcedureNULL(void)
{
    PrintLog("NULL");
}

void CMountProg::ProcedureMNT(void)
{
    RefreshPaths(false);
    std::string requested, path;

	PrintLog("MNT");
	PrintLog(" from %s\n", m_pParam->pRemoteAddr ? m_pParam->pRemoteAddr : "unknown");

    bool found = ReadMountName(requested) && ResolveMountPath(requested, path);
    unsigned char *handle = found ? GetMountHandle(path.c_str()) : NULL;
	if (handle && m_pParam->pRemoteAddr) {
		m_pOutStream->Write(MNT_OK); //OK

		if (m_pParam->nVersion == 1) {
			m_pOutStream->Write(handle, FHSIZE);  //fhandle
		} else {
			m_pOutStream->Write(NFS3_FHSIZE);  //length
			m_pOutStream->Write(handle, NFS3_FHSIZE);  //fhandle
			m_pOutStream->Write(0);  //flavor
		}

        m_mounts.emplace(m_pParam->pRemoteAddr, requested);
	} else {
		m_pOutStream->Write(MNTERR_ACCESS);  //permission denied
    }
}

void CMountProg::WriteString(const std::string &value)
{
    unsigned char zeros[3] = {};
    const auto length = static_cast<unsigned>(value.size());
    m_pOutStream->Write(length);
    m_pOutStream->Write(const_cast<char *>(value.c_str()), length);
    m_pOutStream->Write(zeros, (4 - length % 4) % 4);
}

void CMountProg::ProcedureDUMP(void)
{
    PrintLog("DUMP");
    for (const auto &mount : m_mounts) {
        m_pOutStream->Write(1);
        WriteString(mount.first);
        WriteString(mount.second);
    }
    m_pOutStream->Write(0);
}

void CMountProg::ProcedureUMNT(void)
{
    PrintLog("UMNT");
    // The exported directory may already have disappeared.
    std::string requested;
    if (ReadMountName(requested) && m_pParam->pRemoteAddr)
        m_mounts.erase({m_pParam->pRemoteAddr, requested});
}

void CMountProg::ProcedureEXPORT(void)
{
	PrintLog("EXPORT");

    for (const auto &entry : m_PathMap) {
        m_pOutStream->Write(1);
        WriteString(entry.first);
        m_pOutStream->Write(1);
        WriteString("*");
        m_pOutStream->Write(0); // End of this export's groups.
    }
    m_pOutStream->Write(0); // End of exports, including the empty list.
}

void CMountProg::ProcedureUMNTALL(void)
{
    PrintLog("UMNTALL");
    if (!m_pParam->pRemoteAddr) return;
    const std::string client(m_pParam->pRemoteAddr);
    auto it = m_mounts.lower_bound({client, ""});
    while (it != m_mounts.end() && it->first == client) it = m_mounts.erase(it);
}

void CMountProg::ProcedureNOIMP(void)
{
    PrintLog("NOIMP");
    m_nResult = PRC_NOTIMP;
}

bool CMountProg::ReadMountName(std::string &requested)
{
    unsigned long size;
    if (m_pInStream->Read(&size) != sizeof(size) || !size || size > MAXPATHLEN) return false;
    unsigned int padding = (4 - (size & 3)) & 3;
    requested.resize(size);
    if (size > m_pInStream->GetSize() || padding > m_pInStream->GetSize() - size ||
        m_pInStream->Read(&requested[0], size) != size || m_pInStream->Skip(padding) != padding) return false;
    return requested.find('\0') == std::string::npos && NormalizeMountPath(requested);
}

bool CMountProg::ResolveMountPath(const std::string &requested, std::string &target)
{
    const std::string *selectedRoot = NULL;
    std::string selectedAlias;
    for (const auto &entry : m_PathMap) {
        const auto &alias = entry.first;
        if (requested.compare(0, alias.size(), alias) != 0 ||
            (alias != "/" && requested.size() > alias.size() && requested[alias.size()] != '/')) continue;
        if (!selectedRoot || alias.size() > selectedAlias.size()) {
            selectedRoot = &entry.second;
            selectedAlias = alias;
        }
    }
    if (!selectedRoot) return false;
    std::string suffix = requested.substr(selectedAlias == "/" ? 0 : selectedAlias.size());
    std::replace(suffix.begin(), suffix.end(), '/', '\\');
    std::string root;
    if (!FinalDirectoryPath(*selectedRoot, root) || !FinalDirectoryPath(JoinNfsPath(*selectedRoot, suffix), target)) return false;
    if (_strnicmp(root.c_str(), target.c_str(), root.size()) != 0 ||
        (target.size() > root.size() && !EndsInPathSeparator(root) && target[root.size()] != '\\') ||
        target.size() > MAXPATHLEN) return false;
    RegisterNfsExportRoot(root.c_str());
    return true;
}


bool CMountProg::ExportLine(const std::string &line, bool &retry)
{
    const auto separator = line.find('>');
    if (separator == std::string::npos) return TryExport(line.c_str(), nullptr, retry);
    return TryExport(line.substr(0, separator).c_str(), line.c_str() + separator + 1, retry);
}

// Called under m_mutex. Explicit refresh always rereads the file.
bool CMountProg::RefreshPaths(bool force)
{
    if (!m_pPathFile) return false;
    auto readStamp = [&](PathFileStamp &stamp) {
        HANDLE raw = CreateFileA(m_pPathFile, FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
        if (raw == INVALID_HANDLE_VALUE) return false;
        NfsFile file(raw);
        FILE_BASIC_INFO info;
        LARGE_INTEGER size;
        if (!GetFileInformationByHandleEx(raw, FileBasicInfo, &info, sizeof(info)) ||
            !GetFileSizeEx(raw, &size)) return false;
        // ChangeTime also covers an in-place edit with a restored last-write time.
        stamp = {info.CreationTime.QuadPart, info.LastWriteTime.QuadPart,
                 info.ChangeTime.QuadPart, size.QuadPart};
        return true;
    };
    PathFileStamp before;
    const bool known = readStamp(before);
    if (!force && known && m_haveStamp && before == m_pathFileStamp) {
        // A missing export can become accessible without an edit to the file.
        m_pendingPaths.erase(std::remove_if(m_pendingPaths.begin(), m_pendingPaths.end(),
            [&](const std::string &line) {
                bool retry;
                ExportLine(line, retry);
                return !retry;
            }), m_pendingPaths.end());
        return true;
    }

    m_haveStamp = false;
    std::ifstream pathFile(m_pPathFile);
    if (!pathFile) {
        fprintf(stderr, "Can't open file %s.\n", m_pPathFile);
        return false;
    }
#ifdef WINNFSD_MOUNT_TEST
    extern void NfsTestPathFileRead();
    NfsTestPathFileRead();
#endif
    m_pendingPaths.clear();
    bool registered = false;
    std::string line;
    while (std::getline(pathFile, line)) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#' || line.find('\0') != std::string::npos) continue;
        if (line.find('>') != line.rfind('>')) continue;
        bool retry;
        if (ExportLine(line, retry)) registered = true;
        else if (retry) m_pendingPaths.push_back(line);
    }
    // A concurrent edit or read error must not suppress the next refresh.
    m_haveStamp = known && pathFile.eof() && !pathFile.bad() &&
                  readStamp(m_pathFileStamp) && before == m_pathFileStamp;
    return registered;
}

char *CMountProg::FormatPath(const char *pPath, pathFormats format)
{
    if (!pPath) return NULL;
    size_t len = strlen(pPath);

	//Remove head spaces
	while (*pPath == ' ') {
		++pPath;
		len--;
	}

	//Remove tail spaces
	while (len > 0 && *(pPath + len - 1) == ' ') {
		len--;
	}

	//Is comment?
	if (*pPath == '#') {
		return NULL;
	}

	//Remove head "
	if (*pPath == '"') {
		++pPath;
		len--;
	}

	//Remove tail "
	if (len > 0 && *(pPath + len - 1) == '"') {
		len--;
	}

	std::string trimmed(pPath, len);
	while (trimmed.size() > 1 && trimmed[trimmed.size() - 2] != ':' &&
	       (trimmed.back() == '/' || EndsInPathSeparator(trimmed))) trimmed.pop_back();
	len = trimmed.size();
	if (len < 1) {
		return NULL;
	}

	char *result = (char *)malloc(len + 1);
	if (!result) return NULL;
	strncpy_s(result, len + 1, pPath, len);

	//Check for right path format
	if (format == FORMAT_PATH) {
		for (size_t i = 0; i < len; ++i) if (result[i] == '/') result[i] = '\\';
		if (result[0] == '.') {
			static char path1[MAXPATHLEN];
			if (!_getcwd(path1, MAXPATHLEN)) { free(result); return NULL; }

			if (result[1] == '\0') {
				len = strlen(path1);
				char *resized = (char *)realloc(result, len + 1);
				if (!resized) { free(result); return NULL; }
				result = resized;
				strcpy_s(result, len + 1, path1);
			} else if (result[1] == '\\') {
                if (strlen(path1) + len - 1 >= sizeof(path1)) { free(result); return NULL; }
				strcat_s(path1, result + 1);
				len = strlen(path1);
				char *resized = (char *)realloc(result, len + 1);
				if (!resized) { free(result); return NULL; }
				result = resized;
				strcpy_s(result, len + 1, path1);
			}

		}
		if (len >= 2 && result[1] == ':' && ((result[0] >= 'A' && result[0] <= 'Z') || (result[0] >= 'a' && result[0] <= 'z'))) { //check path format
			char tempPath[MAXPATHLEN] = "\\\\?\\";
            if (len + 4 >= sizeof(tempPath)) { free(result); return NULL; }
			strcat_s(tempPath, result);
			len = strlen(tempPath);
			char *resized = (char *)realloc(result, len + 1);
			if (!resized) { free(result); return NULL; }
			result = resized;
			strcpy_s(result, len + 1, tempPath);
		}

		bool drivePath = len >= 7 && strncmp(result, "\\\\?\\", 4) == 0 && result[5] == ':' && result[6] == '\\' &&
			((result[4] >= 'A' && result[4] <= 'Z') || (result[4] >= 'a' && result[4] <= 'z'));
		bool uncPath = len > 2 && result[0] == '\\' && result[1] == '\\' &&
			strncmp(result, "\\\\?\\", 4) != 0 && strncmp(result, "\\\\.\\", 4) != 0;
		bool extendedUnc = len > 8 && _strnicmp(result, "\\\\?\\UNC\\", 8) == 0;
		if (uncPath || extendedUnc) {
			const char *server = result + (extendedUnc ? 8 : 2);
			const size_t separator = PathSeparator(server, true);
			if (separator == std::string::npos || !separator || !server[separator + 1]) uncPath = extendedUnc = false;
		}
		if (!drivePath && !uncPath && !extendedUnc) {
			printf("Path %s format is incorrect.\n", pPath);
			printf("Please use a full path such as C:\\work or \\\\?\\C:\\work\n");
			free(result);
			return NULL;
		}

	} else if (format == FORMAT_PATHALIAS) {
		if (pPath[1] == ':' && ((pPath[0] >= 'A' && pPath[0] <= 'Z') || (pPath[0] >= 'a' && pPath[0] <= 'z'))) {
            strncpy_s(result, len + 1, pPath, len);
			//transform Windows format to mount path d:\work => /d/work
            result[1] = result[0];
            result[0] = '/';
			std::string alias(result);
			NormalizeMountSeparators(alias);
			strcpy_s(result, len + 1, alias.c_str());
		} else if (pPath[0] != '/') { //check path alias format
			printf("Path alias format is incorrect.\n");
			printf("Please use a path like /exports\n");
			free(result);
			return NULL;
		}
	}

	return result;
}
