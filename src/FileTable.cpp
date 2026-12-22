#include "FileTable.h"
#include "FileTree.h"
#include <string.h>
#include <io.h>
#include <stdio.h>
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#include <sys/stat.h>
#include <errno.h>
#include <limits.h>
#include "tree.hh"

#define FHSIZE 32
#define NFS3_FHSIZE 64

// The file table is process-local. Never let a slot from an older instance
// resolve in this one, even if the same slot number is allocated again.
uint64_t NfsServerEpoch()
{
    static const uint64_t epoch = []() -> uint64_t {
        uint64_t value = 0;
        if (BCryptGenRandom(NULL, reinterpret_cast<PUCHAR>(&value), sizeof(value),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return 0;
        return value;
    }();
    return epoch;
}

static CFileTable g_FileTable;
static CFileTree g_FileTree;

static std::mutex g_exportRootsMutex;
static std::vector<std::string> g_exportRoots;

static bool ReadHandleIdentity(HANDLE handle, FILE_ITEM &item)
{
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info)) return false;
    item.volumeSerial = info.dwVolumeSerialNumber;
    item.fileIndexHigh = info.nFileIndexHigh;
    item.fileIndexLow = info.nFileIndexLow;
    item.creationTimeHigh = info.ftCreationTime.dwHighDateTime;
    item.creationTimeLow = info.ftCreationTime.dwLowDateTime;
    return true;
}

static bool ReadFileIdentity(const char *path, FILE_ITEM &item, DWORD flags = 0)
{
    HANDLE handle = CreateFileA(path, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | flags, NULL);
    if (handle == INVALID_HANDLE_VALUE) return false;
    bool ok = ReadHandleIdentity(handle, item);
    CloseHandle(handle);
    return ok;
}

static bool SameFileIdentity(const FILE_ITEM &a, const FILE_ITEM &b)
{
    return a.volumeSerial == b.volumeSerial && a.fileIndexHigh == b.fileIndexHigh &&
        a.fileIndexLow == b.fileIndexLow && a.creationTimeHigh == b.creationTimeHigh &&
        a.creationTimeLow == b.creationTimeLow;
}

std::string JoinNfsPath(const std::string &directory, const std::string &child)
{
    if (child.empty()) return directory;
    const bool trailing = !directory.empty() && directory.back() == '\\';
    if (child.front() == '\\') return directory + child.substr(trailing ? 1 : 0);
    return directory + (trailing ? "" : "\\") + child;
}

static bool IsPathUnder(const std::string &root, const std::string &path)
{
    return path.size() >= root.size() && _strnicmp(root.c_str(), path.c_str(), root.size()) == 0 &&
        (path.size() == root.size() || root.back() == '\\' || path[root.size()] == '\\');
}

static bool ResolveExistingPath(const std::string &path, std::string &resolved, DWORD &error)
{
    HANDLE handle = CreateFileA(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (handle == INVALID_HANDLE_VALUE) { error = GetLastError(); return false; }
    std::vector<char> buffer(32768);
    DWORD length = GetFinalPathNameByHandleA(handle, &buffer[0], (DWORD)buffer.size(), FILE_NAME_NORMALIZED);
    error = length ? ERROR_SUCCESS : GetLastError();
    CloseHandle(handle);
    if (!length || length >= buffer.size()) return false;
    resolved.assign(&buffer[0], length);
    while (resolved.size() > 7 && resolved.back() == '\\') resolved.pop_back();
    return true;
}

void RegisterNfsExportRoot(const char *path)
{
    if (!path || !*path) return;
    std::lock_guard<std::mutex> lock(g_exportRootsMutex);
    for (const auto &root : g_exportRoots) if (_stricmp(root.c_str(), path) == 0) return;
    g_exportRoots.push_back(path);
}

bool IsNfsPathAllowed(const char *path, bool allowMissing)
{
    if (!path || !*path) return false;
    std::string requested(path), root;
    {
        std::lock_guard<std::mutex> lock(g_exportRootsMutex);
        for (const auto &candidate : g_exportRoots)
            if (IsPathUnder(candidate, requested) && candidate.size() > root.size()) root = candidate;
    }
    if (root.empty()) return false;
    DWORD error = ERROR_SUCCESS;
    std::string resolved;
    if (!ResolveExistingPath(requested, resolved, error)) {
        if (!allowMissing || (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)) return false;
        size_t separator = requested.find_last_of('\\');
        if (separator == std::string::npos) return false;
        // A direct child of a drive shares its last separator with the root.
        if (root.back() == '\\' && separator + 1 == root.size()) ++separator;
        if (separator < root.size() ||
            !ResolveExistingPath(requested.substr(0, separator), resolved, error)) return false;
    }
    return IsPathUnder(root, resolved);
}

unsigned long CFileTable::GetIDByPath(const char *path)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    unsigned char *handle;

    handle = GetHandleByPath(path);
	if (handle == NULL)
	{
		//printf("Can't find id for path %s\n", path);
		return 0;
	}
    unsigned long id;
    memcpy(&id, handle, sizeof(id));
    return id;
}

unsigned char *CFileTable::GetHandleByPath(const char *path)
{
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
	if (!path) return NULL;
	tree_node_<FILE_ITEM> *node;
	FILE_ITEM identity = {};
	if (!ReadFileIdentity(path, identity)) return NULL;

	node = g_FileTree.FindFileItemForPath(path);
	if (node && !SameFileIdentity(node->data, identity)) {
		RemoveItem(path);
		node = NULL;
	}

    if (!node) {
        node = AddItem(path);
        if (!node) return NULL;
        node->data.volumeSerial = identity.volumeSerial;
        node->data.fileIndexHigh = identity.fileIndexHigh;
        node->data.fileIndexLow = identity.fileIndexLow;
        node->data.creationTimeHigh = identity.creationTimeHigh;
        node->data.creationTimeLow = identity.creationTimeLow;
    }

	static thread_local unsigned char snapshot[NFS3_FHSIZE];
	memcpy(snapshot, node->data.handle, sizeof(snapshot));
	return snapshot;
}

bool CFileTable::GetPathByHandle(unsigned char *handle, std::string &path)
{
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
	if (!handle) return false;
	unsigned int id;
	tree_node_<FILE_ITEM>* node;

	memcpy(&id, handle, sizeof(id));

	node = GetItemByID(id);
	if (node && memcmp(handle, node->data.handle, NFS3_FHSIZE) == 0) {
		path.clear();
		g_FileTree.GetNodeFullPath(node, path);
		FILE_ITEM identity = {};
		if (!ReadFileIdentity(path.c_str(), identity)) return false;
		if (!SameFileIdentity(node->data, identity)) {
			RemoveItem(path.c_str());
			return false;
		}
        return true;
	} else {
		return false;
	}
}

bool CFileTable::MatchesOpenHandle(unsigned char *handle, intptr_t nativeHandle)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (!handle || nativeHandle == -1) return false;
    unsigned int id;
    memcpy(&id, handle, sizeof(id));
    tree_node_<FILE_ITEM> *node = GetItemByID(id);
    FILE_ITEM identity = {};
    if (!node || memcmp(handle, node->data.handle, NFS3_FHSIZE) != 0 ||
        !ReadHandleIdentity(reinterpret_cast<HANDLE>(nativeHandle), identity) ||
        !SameFileIdentity(node->data, identity)) return false;
    std::vector<char> buffer(32768);
    DWORD length = GetFinalPathNameByHandleA(reinterpret_cast<HANDLE>(nativeHandle),
        &buffer[0], (DWORD)buffer.size(), FILE_NAME_NORMALIZED);
    if (!length || length >= buffer.size()) return false;
    std::string resolved(&buffer[0], length);
    std::string requested;
    g_FileTree.GetNodeFullPath(node, requested);
    std::string selectedRoot;
    std::lock_guard<std::mutex> rootsLock(g_exportRootsMutex);
    for (const auto &root : g_exportRoots)
        if (IsPathUnder(root, requested) && root.size() > selectedRoot.size()) selectedRoot = root;
    return !selectedRoot.empty() && IsPathUnder(selectedRoot, resolved);
}

tree_node_<FILE_ITEM>* CFileTable::AddItem(const char *path)
{
    const uint64_t epoch = NfsServerEpoch();
    if (!epoch || m_items.size() >= UINT_MAX) return NULL;
    unsigned int id = static_cast<unsigned int>(m_items.size());
    unsigned char *handle = new unsigned char[NFS3_FHSIZE]();
    memcpy(handle, &id, sizeof(id));
    memcpy(handle + NFS_EPOCH_OFFSET, &epoch, sizeof(epoch));
    m_items.push_back(NULL);
    g_FileTree.AddItem(path, handle);
    m_items[id] = g_FileTree.FindFileItemForPath(path);
    return m_items[id];
}

tree_node_<FILE_ITEM>* CFileTable::GetItemByID(unsigned int id)
{
    return id < m_items.size() ? m_items[id] : NULL;
}

void CFileTable::InvalidateSubtree(tree_node_<FILE_ITEM>* node)
{
    if (node->data.handle) {
        unsigned int id;
        memcpy(&id, node->data.handle, sizeof(id));
        if (GetItemByID(id) == node) m_items[id] = NULL;
    }
    for (auto *child = node->first_child; child; child = child->next_sibling)
        InvalidateSubtree(child);
}

bool CFileTable::RemoveItem(const char *path)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (!path) return false;
    auto *node = g_FileTree.FindFileItemForPath(path);
    if (!node) return false;
    InvalidateSubtree(node);
    g_FileTree.RemoveItem(path);
    return true;
}

void CFileTable::RenameFile(const char *pathFrom, const char* pathTo)
{
	std::lock_guard<std::recursive_mutex> lock(m_mutex);
	if (!pathFrom || !pathTo) return;
	g_FileTree.RenameItem(pathFrom, pathTo);
}

bool FileExists(const char *path)
{
    if (!path) return false;
    intptr_t handle;
    struct _finddata_t fileinfo;

    handle = _findfirst(path, &fileinfo);
    if (handle == -1) return false;
    _findclose(handle);
    const char *name = strrchr(path, '\\');
    return strcmp(fileinfo.name, name ? name + 1 : path) == 0;
}

unsigned long GetFileID(const char *path)
{
    return g_FileTable.GetIDByPath(path);
}

unsigned char *GetFileHandle(const char *path)
{
    return g_FileTable.GetHandleByPath(path);
}

bool GetFilePath(unsigned char *handle, std::string &filePath)
{
    return g_FileTable.GetPathByHandle(handle, filePath);
}

bool IsExpectedOpenFile(unsigned char *handle, intptr_t nativeHandle)
{
    return g_FileTable.MatchesOpenHandle(handle, nativeHandle);
}

unsigned long RenameDirectory(const char *pathFrom, const char *pathTo)
{
    FILE_ITEM from = {}, to = {};
    // Compare the directory entries themselves, not their symlink targets.
    if (!ReadFileIdentity(pathFrom, from, FILE_FLAG_OPEN_REPARSE_POINT))
        return ERROR_FILE_NOT_FOUND;
    DWORD flags = MOVEFILE_WRITE_THROUGH | MOVEFILE_REPLACE_EXISTING;
    if (ReadFileIdentity(pathTo, to, FILE_FLAG_OPEN_REPARSE_POINT) && SameFileIdentity(from, to)) {
        // Two existing directory entries for the same object are a no-op.
        // If only the requested spelling is missing, Windows resolved the
        // destination through its case-insensitive lookup. Rename that entry.
        if (strcmp(pathFrom, pathTo) == 0 || FileExists(pathTo) ||
            CompareStringA(LOCALE_INVARIANT, NORM_IGNORECASE, pathFrom, -1, pathTo, -1) != CSTR_EQUAL)
            return ERROR_SUCCESS;
        flags = MOVEFILE_WRITE_THROUGH;
    }

    // One same-volume rename. Never delete the destination or fall back to a copy.
    if (!MoveFileExA(pathFrom, pathTo, flags))
        return GetLastError();

    g_FileTable.RemoveItem(pathTo);
    g_FileTable.RenameFile(pathFrom, pathTo);
    return ERROR_SUCCESS;
}

bool RemoveFile(const char *path)
{
	int nMode = 0;
	nMode |= S_IREAD;
	nMode |= S_IWRITE;
	_chmod(path, nMode);

    if (remove(path) == 0){
        g_FileTable.RemoveItem(path);
        return true;
    }
    return false;
}

int RemoveFolder(const char *path)
{
	int nMode = 0;
	unsigned long errorCode = 0;
	nMode |= S_IREAD;
	nMode |= S_IWRITE;
	_chmod(path, nMode);

    if (RemoveDirectory(path) != 0) {
		std::string directory(path);
        g_FileTable.RemoveItem((directory + "\\.").c_str());
        g_FileTable.RemoveItem((directory + "\\..").c_str());
		g_FileTable.RemoveItem(path);
        return 0;
    }
    errorCode = GetLastError();
    return errorCode;
}

void RemovePathFromFileTable(char *path)
{
    g_FileTable.RemoveItem(path);
}
