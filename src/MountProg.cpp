#include "MountProg.h"
#include "FileTable.h"
#include <string.h>
#include <map>
#include <fstream>
#include <sstream>
#include <iostream>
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
    while (result.size() > 7 && result.back() == '\\') result.pop_back();
    return true;
}

CMountProg::CMountProg() : CRPCProg()
{
    m_nMountNum = 0;
    m_pPathFile = NULL;
    memset(m_pClientAddr, 0, sizeof(m_pClientAddr));
}

CMountProg::~CMountProg()
{
    int i;

    if (m_pPathFile) {
        free(m_pPathFile);
        m_pPathFile = NULL;
    }	

    for (i = 0; i < MOUNT_NUM_MAX; i++) {
        delete[] m_pClientAddr[i];
    }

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
		return true;
	}

	pathFile.close();
	free(formattedFile);
	return false;
}

void CMountProg::Export(const char *path, const char *pathAlias)
{
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
	char *formattedPath = FormatPath(path, FORMAT_PATH);
	char *formattedAlias = FormatPath(pathAlias, FORMAT_PATHALIAS);

	if (formattedPath != NULL && formattedAlias != NULL) {
		if (m_PathMap.count(formattedAlias) == 0) {
			m_PathMap[formattedAlias] = formattedPath;
			printf("Path #%i is: %s, path alias is: %s\n", m_PathMap.size(), path, pathAlias);
		} else {
			printf("Path %s with path alias %s already known\n", path, pathAlias);
		}

	}
	free(formattedPath);
	free(formattedAlias);

}

bool CMountProg::Refresh()
{
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
	if (m_pPathFile != NULL) {
		ReadPathsFromFile(m_pPathFile);
		return true;
	}

	return false;
}

int CMountProg::GetMountNumber(void)
{
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_nMountNum;  //the number of clients mounted
}

char *CMountProg::GetClientAddr(int nIndex)
{
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
    int i;

    if (nIndex < 0 || nIndex >= m_nMountNum) {
        return NULL;
    }

    for (i = 0; i < MOUNT_NUM_MAX; i++) {
        if (m_pClientAddr[i] != NULL) {
            if (nIndex == 0) {
                static thread_local std::string address;
                address = m_pClientAddr[i];
                return &address[0];
            } else {
                --nIndex;
            }
        }

    }
    return NULL;
}

int CMountProg::Process(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam)
{
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
    static PPROC pf[] = { &CMountProg::ProcedureNULL, &CMountProg::ProcedureMNT, &CMountProg::ProcedureNOIMP, &CMountProg::ProcedureUMNT, &CMountProg::ProcedureUMNTALL, &CMountProg::ProcedureEXPORT };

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
	Refresh();
    char *path = NULL;
	int i;

	PrintLog("MNT");
	PrintLog(" from %s\n", m_pParam->pRemoteAddr ? m_pParam->pRemoteAddr : "unknown");

	bool found = GetPath(&path);
	unsigned char *handle = found ? GetFileHandle(path) : NULL;
	if (handle && m_pParam->pRemoteAddr) {
		m_pOutStream->Write(MNT_OK); //OK

		if (m_pParam->nVersion == 1) {
			m_pOutStream->Write(handle, FHSIZE);  //fhandle
		} else {
			m_pOutStream->Write(NFS3_FHSIZE);  //length
			m_pOutStream->Write(handle, NFS3_FHSIZE);  //fhandle
			m_pOutStream->Write(0);  //flavor
		}

		for (i = 0; i < MOUNT_NUM_MAX; i++) {
			if (m_pClientAddr[i] == NULL) { //search an empty space
				m_pClientAddr[i] = new char[strlen(m_pParam->pRemoteAddr) + 1];
				strcpy_s(m_pClientAddr[i], (strlen(m_pParam->pRemoteAddr) + 1), m_pParam->pRemoteAddr);  //remember the client address
				++m_nMountNum;
				break;
			}
		}
	} else {
		m_pOutStream->Write(MNTERR_ACCESS);  //permission denied
    }
}

void CMountProg::ProcedureUMNT(void)
{
	char *path = NULL;
    int i;

    PrintLog("UMNT");
    GetPath(&path);
    if (!m_pParam->pRemoteAddr) return;
    PrintLog(" from %s", m_pParam->pRemoteAddr);

    for (i = 0; i < MOUNT_NUM_MAX; i++) {
        if (m_pClientAddr[i] != NULL) {
            if (strcmp(m_pParam->pRemoteAddr, m_pClientAddr[i]) == 0) { //address match
                delete[] m_pClientAddr[i];  //remove this address
                m_pClientAddr[i] = NULL;
                --m_nMountNum;
                break;
            }
        }
    }
}

void CMountProg::ProcedureEXPORT(void)
{
	PrintLog("EXPORT");

	for (auto const &exportedPath : m_PathMap) {
		const char* path = exportedPath.first.c_str();
		int length = strlen(path);
		// dirpath
		m_pOutStream->Write(1);
		m_pOutStream->Write(length);
		m_pOutStream->Write(const_cast<char*>(path), length);
		int fillBytes = (length % 4);
		if (fillBytes > 0) {
			fillBytes = 4 - fillBytes;
			m_pOutStream->Write(".", fillBytes);
		}
		// groups
		m_pOutStream->Write(1);
		m_pOutStream->Write(1);
		m_pOutStream->Write("*", 1);
		m_pOutStream->Write("...", 3);
		m_pOutStream->Write(0);
	}

	m_pOutStream->Write(0);
	m_pOutStream->Write(0);
}

void CMountProg::ProcedureUMNTALL(void)
{
	PrintLog("UMNTALL NOIMP");
	m_nResult = PRC_NOTIMP;
}

void CMountProg::ProcedureNOIMP(void)
{
    PrintLog("NOIMP");
    m_nResult = PRC_NOTIMP;
}

bool CMountProg::GetPath(char **returnPath)
{
    unsigned long size;
    if (!returnPath || m_pInStream->Read(&size) != sizeof(size) || size > MAXPATHLEN) return false;
    unsigned int padding = (4 - (size & 3)) & 3;
    if (size > m_pInStream->GetSize() || padding > m_pInStream->GetSize() - size ||
        m_pInStream->Read(m_pathBuffer, size) != size || m_pInStream->Skip(padding) != padding) return false;
    if (memchr(m_pathBuffer, '\0', size)) return false;
    std::string requested(m_pathBuffer, size);
    std::replace(requested.begin(), requested.end(), '\\', '/');
    while (requested.size() > 1 && requested.back() == '/') requested.pop_back();
    if (requested.empty() || requested[0] != '/') return false;
    for (size_t start = 1; start < requested.size();) {
        size_t end = requested.find('/', start);
        std::string component = requested.substr(start, end - start);
        if (component == "." || component == ".." || component.find(':') != std::string::npos) return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    const std::string *selectedRoot = NULL;
    std::string selectedAlias;
    for (const auto &entry : m_PathMap) {
        std::string alias = entry.first;
        std::replace(alias.begin(), alias.end(), '\\', '/');
        while (alias.size() > 1 && alias.back() == '/') alias.pop_back();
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
    std::string root, target;
    if (!FinalDirectoryPath(*selectedRoot, root) || !FinalDirectoryPath(JoinNfsPath(*selectedRoot, suffix), target)) return false;
    if (_strnicmp(root.c_str(), target.c_str(), root.size()) != 0 ||
        (target.size() > root.size() && root.back() != '\\' && target[root.size()] != '\\') ||
        target.size() >= sizeof(m_finalPath)) return false;
    RegisterNfsExportRoot(root.c_str());
    memcpy(m_finalPath, target.c_str(), target.size() + 1);
    *returnPath = m_finalPath;
    return true;
}


bool CMountProg::ReadPathsFromFile(const char* sFileName)
{
	std::ifstream pathFile(sFileName);

	if (pathFile.is_open()) {
		std::string line, path;
		std::vector<std::string> paths;
		std::istringstream ss;

		while (std::getline(pathFile, line)) {
			ss.clear();
			paths.clear();
			ss.str(line);

			// split path and alias separated by '>'
			while (std::getline(ss, path, '>')) {
				paths.push_back(path);
			}
			if (paths.size() < 1) {
				continue;
			}
			if (paths.size() < 2) {
				paths.push_back(paths[0]);
			}

			// clean path, trim spaces and slashes (except drive letter)
			paths[0].erase(paths[0].find_last_not_of(" ") + 1);
			if (paths[0].size() < 2 || (paths[0].substr(paths[0].size() - 2) != ":\\" && paths[0].substr(paths[0].size() - 2) != ":/")) {
				paths[0].erase(paths[0].find_last_not_of("/\\ ") + 1);
			}

			Export(paths[0].c_str(), paths[1].c_str());
		}
	} else {
		printf("Can't open file %s.\n", sFileName);
		return false;
	}

	return true;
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

	//Remove windows tail slashes (except when its only a drive letter)
	while (len > 1 && *(pPath + len - 2) != ':' && *(pPath + len - 1) == '\\') {
		len--;
	}

	//Remove unix tail slashes
	while (len > 1 && *(pPath + len - 2) != ':' && *(pPath + len - 1) == '/') {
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
			const char *separator = strchr(server, '\\');
			if (!separator || separator == server || !separator[1]) uncPath = extendedUnc = false;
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
			for (size_t i = 2; i < strlen(result); i++) {
				if (result[i] == '\\') {
                    result[i] = '/';
				}
			}
		} else if (pPath[0] != '/') { //check path alias format
			printf("Path alias format is incorrect.\n");
			printf("Please use a path like /exports\n");
			free(result);
			return NULL;
		}
	}

	return result;
}
