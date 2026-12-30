#ifndef _FILETABLE_H_
#define _FILETABLE_H_

#include <string>
#include <functional>
#include <future>
#include <vector>

#include "tree.hh"
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdint.h>
#include <windows.h>

struct FileIdentity
{
    unsigned long volumeSerial, fileIndexHigh, fileIndexLow;
    unsigned long creationTimeHigh, creationTimeLow;
};

// A failed lookup alone does not establish that the object was replaced.
struct FileIdentityCheck
{
    const FileIdentity &expected;
    bool changed;
};

struct FILE_ITEM {
    std::string path;
    unsigned char handle[64] = {};
    FileIdentity identity = {};
    DWORD attributesHint = 0; // Only predicts the desired access for the next open.
    bool revalidated = false; // This path or a descendant was validated since sampling.
};

struct CloseNfsFile {
    void operator()(void *file) const;
};
using NfsFile = std::unique_ptr<void, CloseNfsFile>;

// Keep the identity check and the attributes it read together for one request.
struct NfsMetadata {
    NfsFile file;
    BY_HANDLE_FILE_INFORMATION info = {};
    // On failure, distinguish a Windows error from a rejected handle identity.
    DWORD error = ERROR_SUCCESS;
    explicit operator bool() const { return static_cast<bool>(file); }
    bool IsRegularFile() const {
        return file && !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
    }
};

// ACCESS can request rights on the identity open. Only reuse that result
// when the actual rights match and the name still matches after sampling.
struct NfsAccessProbe {
    std::function<DWORD(DWORD)> desired;
    std::function<void(NfsMetadata &)> sample;
    DWORD attempted = 0;
    DWORD opened = 0;
    bool sameName = false;
};

class CFileTable
{
    public:
    unsigned char *GetHandleByPath(const char *path, FileIdentityCheck *check = nullptr, NfsMetadata *opened = nullptr);
    enum class OpenMode { InternalPath, Attributes, Read, LinkSource };
    NfsMetadata OpenByHandle(unsigned char *handle, std::string &path, OpenMode mode,
                             NfsAccessProbe *probe = nullptr);
    bool MatchesOpenHandle(unsigned char *handle, intptr_t nativeHandle, DWORD *error);
    bool RemoveItem(const char *path);
    unsigned char *Mount(const char *path);
    bool EnsureParents(const char *path);
    void RenameFile(const char *pathFrom, const char *pathTo, const FileIdentity &source);

    private:
    // The table grows with peak live handles. Reusing an index requires a fresh generation.
    std::vector<tree_node_<FILE_ITEM>*> m_items;
    std::vector<unsigned int> m_freeSlots;
    uint64_t m_nextGeneration = 1;
    std::recursive_mutex m_mutex;
    std::mutex m_sweepMutex;
    ULONGLONG m_sweepAfter = 0;
    size_t m_sweepCursor = 0;
    unsigned m_probeDelay = 0, m_sweepRemaining = 0;
    struct SweepProbe {
        unsigned char handle[sizeof(FILE_ITEM::handle)] = {};
        std::string path, root;
        bool missing = false;
    };
    struct RemoteSweep {
        SweepProbe probes[2];
        ULONGLONG after = 0;
        bool retryLast = false;
    };
    std::future<RemoteSweep> m_remoteSweep;
#ifdef WINNFSD_TABLE_TEST
    friend bool NfsTestWaitForSweep();
    friend void NfsTestTableSizes(size_t &, size_t &, size_t &);
#endif
    unsigned char *FindOrAdd(const char *path, FileIdentityCheck *check = nullptr,
                             NfsMetadata *opened = nullptr, bool *added = nullptr);
    void SweepMissing();
    void RetireMissing(const unsigned char *handle, const std::string &path);
    void RetireIfUnchanged(const unsigned char *handle, const std::string &path, bool deferred = false);
    tree_node_<FILE_ITEM>* AddItem(const char *path);
    tree_node_<FILE_ITEM>* GetItemByID(unsigned int id);
    void InvalidateSubtree(tree_node_<FILE_ITEM>* node);
};

// Both the 32-byte MOUNT v1 and 64-byte NFSv3 handles carry the complete identity.
constexpr unsigned int NFS_GENERATION_OFFSET = 16;
constexpr unsigned int NFS_EPOCH_OFFSET = 24;
uint64_t NfsServerEpoch();
// MOUNT and NFS share one path tree. Lock the namespace before the table.
std::shared_timed_mutex &NfsNamespaceMutex();
std::string JoinNfsPath(const std::string &directory, const std::string &child);
extern bool FileExists(const char *path);
bool ResolveFileName(std::string &path);
bool IsUncPath(const std::string &path);
uint64_t GetFileID(const BY_HANDLE_FILE_INFORMATION &info);
uint64_t GetFileID(const char *path);
uint64_t ParentDirectoryID(const std::string &path, uint64_t self);
bool ReadHandleIdentity(void *handle, FileIdentity &identity);
extern unsigned char *GetFileHandle(const char *path, FileIdentityCheck *check = nullptr);
unsigned char *GetMountHandle(const char *path);
extern bool GetFilePath(unsigned char *handle, std::string &filePath);
NfsMetadata OpenNfsAttributes(unsigned char *handle, std::string &path, NfsAccessProbe *probe = nullptr);
NfsMetadata OpenNfsLinkSource(unsigned char *handle, std::string &path);
NfsFile OpenNfsDirectoryTarget(const std::string &path, DWORD &error);
NfsFile OpenNfsRead(unsigned char *handle, std::string &path);
NfsMetadata LookupNfsAttributes(const char *path, unsigned char *handle);
extern bool IsExpectedOpenFile(unsigned char *handle, intptr_t nativeHandle, DWORD *error = nullptr);
extern void RegisterNfsExportRoot(const char *path);
extern bool IsNfsPathAllowed(const char *path, bool allowMissing = false);
unsigned long RenameDirectory(const char *pathFrom, const char *pathTo,
                              const std::function<bool(unsigned)> &wait = {});
DWORD RemoveFolder(const char *path);
DWORD RemoveFile(const char *path);
#endif
