#include "FileTable.h"
#include "FileTree.h"
#include "conv.h"
#include <algorithm>
#include <chrono>
#ifdef WINNFSD_PROFILE
#include "../tests/benchmarks/profile.h"
#endif
#include <string.h>
#include <io.h>
#include <stdio.h>
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#include <limits.h>
#include "tree.hh"

static constexpr size_t kHandleSize = sizeof(FILE_ITEM::handle);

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

void CloseNfsFile::operator()(void *file) const
{
    CloseHandle(file);
}

static bool ReadIdentity(HANDLE handle, FileIdentity &item, BY_HANDLE_FILE_INFORMATION &info)
{
    if (!GetFileInformationByHandle(handle, &info)) return false;
    item.volumeSerial = info.dwVolumeSerialNumber;
    item.fileIndexHigh = info.nFileIndexHigh;
    item.fileIndexLow = info.nFileIndexLow;
    item.creationTimeHigh = info.ftCreationTime.dwHighDateTime;
    item.creationTimeLow = info.ftCreationTime.dwLowDateTime;
    return true;
}

bool ReadHandleIdentity(HANDLE handle, FileIdentity &item)
{
    BY_HANDLE_FILE_INFORMATION info;
    return ReadIdentity(handle, item, info);
}

static NfsFile OpenIdentity(const char *path, FileIdentity &item, BY_HANDLE_FILE_INFORMATION &info,
                            CFileTable::OpenMode mode = CFileTable::OpenMode::Attributes, DWORD *openError = nullptr,
                            NfsAccessProbe *probe = nullptr)
{
#ifdef WINNFSD_STORAGE_TEST
    extern DWORD NfsTestOpenError(const char *);
    if (openError && (*openError = NfsTestOpenError(path)) != ERROR_SUCCESS) return {};
#endif
    // Windows ignores data sharing restrictions on an attributes-only open.
    // Pin the source name through CreateHardLink, just as READ pins its data.
    const bool read = mode == CFileTable::OpenMode::Read;
    const bool link = mode == CFileTable::OpenMode::LinkSource;
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | (read || link ? 0 : FILE_SHARE_DELETE);
    const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT | (read ? 0 : FILE_FLAG_BACKUP_SEMANTICS);
    const DWORD access = read ? GENERIC_READ : FILE_READ_ATTRIBUTES | (link ? FILE_READ_DATA : 0);
    const DWORD extra = probe ? probe->attempted : 0;
#ifdef WINNFSD_PROFILE
    ++profile::sample.opens;
    if (probe) {
        ++profile::sample.combined;
        profile::sample.mask = extra;
    }
#endif
    auto open = [&](DWORD rights) {
#ifdef WINNFSD_STORAGE_TEST
        extern bool NfsTestDenyAccess(DWORD);
        if (probe && NfsTestDenyAccess(rights)) {
            SetLastError(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }
#endif
        return CreateFileA(path, access | rights, share, NULL, OPEN_EXISTING, flags, NULL);
    };
    HANDLE handle = open(extra);
    if (probe) probe->opened = extra;
    if (handle == INVALID_HANDLE_VALUE && extra) {
        const DWORD error = GetLastError();
#ifdef WINNFSD_PROFILE
        profile::sample.error = error;
        ++profile::sample.fallback;
#endif
        // Reuse a successful subset for identity. GrantedAccess still checks
        // every right that the smaller open did not establish.
        DWORD subset = 0;
        if (error == ERROR_SHARING_VIOLATION && (extra & GENERIC_READ) &&
            (extra & (GENERIC_WRITE | DELETE))) {
            subset = extra & (GENERIC_READ | FILE_EXECUTE);
        } else if (error == ERROR_ACCESS_DENIED && (extra & FILE_DELETE_CHILD)) {
            // Directory MODIFY and DELETE both depend on FILE_DELETE_CHILD.
            subset = extra & ~FILE_DELETE_CHILD;
        }
        if (subset) {
            probe->opened = subset;
            handle = open(subset);
#ifdef WINNFSD_PROFILE
            if (handle == INVALID_HANDLE_VALUE) ++profile::sample.fallback;
#endif
        }
        if (handle == INVALID_HANDLE_VALUE) {
            // Retry unexpected errors on the validated object. A denied
            // probe still allows metadata and individual rights checks.
            if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION)
                probe->attempted = 0;
            probe->opened = 0;
            handle = open(0);
        }
    }
    if (handle == INVALID_HANDLE_VALUE) {
        if (openError) *openError = GetLastError();
        return {};
    }
    NfsFile file(handle);
    if (!ReadIdentity(handle, item, info)) {
        if (openError) *openError = GetLastError();
        return {};
    }
    return file;
}

static bool ReadFileIdentity(const char *path, FileIdentity &item, DWORD *attributes = nullptr)
{
    BY_HANDLE_FILE_INFORMATION info;
    auto file = OpenIdentity(path, item, info);
    if (file && attributes) *attributes = info.dwFileAttributes;
    return static_cast<bool>(file);
}

static bool SameFileIndex(const FileIdentity &a, const FileIdentity &b)
{
    return a.volumeSerial == b.volumeSerial && a.fileIndexHigh == b.fileIndexHigh &&
        a.fileIndexLow == b.fileIndexLow;
}

static bool SameFileIdentity(const FileIdentity &a, const FileIdentity &b)
{
    return SameFileIndex(a, b) && a.creationTimeHigh == b.creationTimeHigh &&
           a.creationTimeLow == b.creationTimeLow;
}

std::string JoinNfsPath(const std::string &directory, const std::string &child)
{
    if (child.empty()) return directory;
    const bool trailing = EndsInPathSeparator(directory);
    if (child.front() == '\\') return directory + child.substr(trailing ? 1 : 0);
    return directory + (trailing ? "" : "\\") + child;
}

static bool IsPathUnder(const std::string &root, const std::string &path)
{
    return path.size() >= root.size() && _strnicmp(root.c_str(), path.c_str(), root.size()) == 0 &&
        (path.size() == root.size() || EndsInPathSeparator(root) || path[root.size()] == '\\');
}

// SMB may report ERROR_BAD_NET_RESP for a normalized final path even though
// FileNormalizedNameInfo succeeds. Never trust the opened spelling alone.
static DWORD VerifiedUncPath(HANDLE handle, char *buffer, DWORD capacity)
{
    const DWORD length = GetFinalPathNameByHandleA(handle, buffer, capacity, FILE_NAME_OPENED);
    if (length <= 8 || length >= capacity || strncmp(buffer, "\\\\?\\UNC\\", 8) != 0) return 0;

    // Compare the entire normalized name, including the leading \server\share.
    std::vector<wchar_t> opened(length);
    const int chars = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, buffer + 7, length - 7,
                                          opened.data(), length);
    if (!chars) return 0;
    const DWORD bytes = chars * sizeof(wchar_t);
    std::vector<BYTE> storage(sizeof(FILE_NAME_INFO) + bytes);
    auto *info = reinterpret_cast<FILE_NAME_INFO *>(storage.data());
    if (!GetFileInformationByHandleEx(handle, FileNormalizedNameInfo, info, (DWORD)storage.size()) ||
        info->FileNameLength != bytes || memcmp(info->FileName, opened.data(), bytes) != 0) return 0;
    return length;
}

static bool ResolveOpenPath(HANDLE handle, std::string &resolved, DWORD &error)
{
#ifdef WINNFSD_STORAGE_TEST
    extern DWORD NfsTestResolveOpenPath();
    error = NfsTestResolveOpenPath();
    if (error) return false;
#endif
    static thread_local char buffer[32768];
    DWORD length = GetFinalPathNameByHandleA(handle, buffer, sizeof(buffer), FILE_NAME_NORMALIZED);
    error = length ? ERROR_SUCCESS : GetLastError();
    if (error == ERROR_BAD_NET_RESP) {
        length = VerifiedUncPath(handle, buffer, sizeof(buffer));
        if (length) error = ERROR_SUCCESS;
    }
    if (length >= sizeof(buffer)) error = ERROR_INSUFFICIENT_BUFFER;
    if (!length || length >= sizeof(buffer)) return false;
    resolved.assign(buffer, length);
    while (resolved.size() > 7 && EndsInPathSeparator(resolved)) resolved.pop_back();
    return true;
}

static NfsFile OpenExistingPath(const std::string &path, DWORD flags, DWORD &error)
{
    HANDLE handle = CreateFileA(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | flags, NULL);
    if (handle == INVALID_HANDLE_VALUE) { error = GetLastError(); return {}; }
    return NfsFile(handle);
}

static bool ResolveExistingPath(const std::string &path, std::string &resolved, DWORD &error,
                                DWORD flags = 0)
{
    auto file = OpenExistingPath(path, flags, error);
    return file && ResolveOpenPath(file.get(), resolved, error);
}

enum class RootSelection { Innermost, Outermost };

static std::string ExportRootFor(const std::string &requested, RootSelection selection = RootSelection::Innermost)
{
    std::string root;
    std::lock_guard<std::mutex> lock(g_exportRootsMutex);
    for (const auto &candidate : g_exportRoots) {
        if (!IsPathUnder(candidate, requested)) continue;
        if (root.empty() || (selection == RootSelection::Innermost
            ? candidate.size() > root.size() : candidate.size() < root.size())) root = candidate;
    }
    return root;
}

static bool IsOpenPathAllowed(HANDLE file, const std::string &requested, DWORD *failure = nullptr,
                              NfsAccessProbe *probe = nullptr)
{
    const auto root = ExportRootFor(requested);
    if (root.empty()) return false;
    std::string resolved;
    DWORD error;
    if (!ResolveOpenPath(file, resolved, error)) {
        if (failure) *failure = error;
        return false;
    }
    if (probe) probe->sameName = resolved == requested;
    return IsPathUnder(root, resolved);
}

NfsFile OpenNfsDirectoryTarget(const std::string &path, DWORD &error)
{
    // Validate the actual junction target used for relative creation.
    error = ERROR_ACCESS_DENIED;
    auto target = OpenExistingPath(path, 0, error);
    if (!target || !IsOpenPathAllowed(target.get(), path, &error)) return {};
    return target;
}

void RegisterNfsExportRoot(const char *path)
{
    if (!path || !*path) return;
    std::lock_guard<std::mutex> lock(g_exportRootsMutex);
    for (const auto &root : g_exportRoots) if (_stricmp(root.c_str(), path) == 0) return;
    g_exportRoots.push_back(path);
}

static bool CheckNfsPath(const char *path, bool allowMissing, DWORD &error)
{
    error = ERROR_SUCCESS;
    if (!path || !*path) return false;
    std::string requested(path);
    const auto root = ExportRootFor(requested);
    if (root.empty()) return false;
    std::string resolved;
    if (!ResolveExistingPath(requested, resolved, error)) {
        if (error == ERROR_CANT_ACCESS_FILE) {
            // NFS reparse points store link text for the client. Windows cannot
            // traverse them. Validate the final entry itself, never its target.
            FileIdentity identity;
            BY_HANDLE_FILE_INFORMATION info;
            error = ERROR_SUCCESS;
            auto file = OpenIdentity(path, identity, info, CFileTable::OpenMode::Attributes, &error);
            if (!file) return false;
            FILE_ATTRIBUTE_TAG_INFO tag;
            if (!GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo, &tag, sizeof(tag))) {
                error = GetLastError();
                return false;
            }
            return tag.ReparseTag == IO_REPARSE_TAG_NFS && IsOpenPathAllowed(file.get(), requested, &error);
        }
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
        // A dangling final link still has its own identity. Resolve its parent
        // normally, and never retry an existing out-of-export target this way.
        DWORD attrs = GetFileAttributesA(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            return ResolveExistingPath(requested, resolved, error, FILE_FLAG_OPEN_REPARSE_POINT) &&
                   IsPathUnder(root, resolved);
        if (!allowMissing) return false;
        size_t separator = PathSeparator(requested);
        if (separator == std::string::npos) return false;
        // A direct child of a drive shares its last separator with the root.
        if (EndsInPathSeparator(root) && separator + 1 == root.size()) ++separator;
        if (separator < root.size() ||
            !ResolveExistingPath(requested.substr(0, separator), resolved, error)) return false;
    }
    return IsPathUnder(root, resolved);
}

bool IsNfsPathAllowed(const char *path, bool allowMissing)
{
    DWORD error;
    return CheckNfsPath(path, allowMissing, error);
}

static bool IsEntryAllowed(HANDLE file, const std::string &path, DWORD attributes, DWORD &error,
                           NfsAccessProbe *probe = nullptr)
{
    // The metadata handle names the link itself. Also check its target.
    return IsOpenPathAllowed(file, path, &error, probe) &&
        (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT) || CheckNfsPath(path.c_str(), false, error));
}

unsigned char *CFileTable::GetHandleByPath(const char *path, FileIdentityCheck *check, NfsMetadata *opened)
{
    bool added = false;
    auto *handle = FindOrAdd(path, check, opened, &added);
    // Only top-level lookups can sweep. Mount and EnsureParents hold the
    // recursive lock and may still have pointers into the tree.
    if (added) SweepMissing();
    return handle;
}

// Called under the table lock. Retiring a directory invalidates its entire
// subtree, so a newer successful open also supersedes probes of its parents.
static void RevalidatePath(tree_node_<FILE_ITEM> *node)
{
    for (; node; node = node->parent)
        node->data.revalidated = true;
}

unsigned char *CFileTable::FindOrAdd(const char *path, FileIdentityCheck *check, NfsMetadata *opened, bool *added)
{
    if (!path) return NULL;
    FileIdentity identity = {};
#ifdef WINNFSD_STORAGE_TEST
    extern bool NfsTestFailCreateLookup();
    if (check && NfsTestFailCreateLookup()) return NULL;
#endif
    NfsMetadata entry;
    auto open = [&] {
        entry.file = OpenIdentity(path, identity, entry.info);
        return entry && (!opened || IsEntryAllowed(entry.file.get(), path, entry.info.dwFileAttributes, entry.error));
    };
    if (!open()) return NULL;
#ifdef WINNFSD_PROFILE
    profile::Timer timer;
#endif
    std::unique_lock<std::recursive_mutex> lock(m_mutex);
#ifdef WINNFSD_PROFILE
    profile::sample.wait += timer.lap();
    profile::Hold hold;
#endif
    auto *node = g_FileTree.FindFileItemForPath(path);
    // A faster lookup may have published a replacement while we were opening.
    // Reopen outside the lock only for standalone metadata lookups. Mount
    // and parent creation may be holding the recursive lock and tree nodes.
    if (node && !SameFileIdentity(node->data.identity, identity)) {
#ifdef WINNFSD_PROFILE
        ++profile::sample.conflicts;
#endif
        if (opened && added) {
            unsigned char previous[kHandleSize];
            memcpy(previous, node->data.handle, sizeof(previous));
            node = nullptr;
#ifdef WINNFSD_PROFILE
            profile::sample.hold += hold.timer.lap();
            profile::Timer reopen;
#endif
            lock.unlock();
            if (!open()) return NULL;
#ifdef WINNFSD_STORAGE_TEST
            extern void NfsTestConflictReopened();
            NfsTestConflictReopened();
#endif
#ifdef WINNFSD_PROFILE
            profile::sample.reopen += reopen.lap();
#endif
            lock.lock();
#ifdef WINNFSD_PROFILE
            profile::sample.wait += reopen.lap();
            hold.timer.lap();
#endif
            node = g_FileTree.FindFileItemForPath(path);
            // A second publication won the race. Resolve once under the
            // lock instead of retiring the winner using an older open.
            if ((!node || memcmp(previous, node->data.handle, sizeof(previous))) && !open()) return NULL;
        } else if (!open()) return NULL;
    }
    if (check && !SameFileIdentity(check->expected, identity)) {
        check->changed = true;
        return NULL;
    }

    if (node && !SameFileIdentity(node->data.identity, identity)) {
        RemoveItem(path);
        node = nullptr;
    }

    if (!node) {
        node = AddItem(path);
        if (!node) return NULL;
        node->data.identity = identity;
        if (added) *added = true;
    }

    node->data.attributesHint = entry.info.dwFileAttributes;
    RevalidatePath(node);
    if (opened) *opened = std::move(entry);
	static thread_local unsigned char snapshot[kHandleSize];
	memcpy(snapshot, node->data.handle, sizeof(snapshot));
	return snapshot;
}

static bool MissingName(DWORD error)
{
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

static bool ConfirmMissing(const std::string &path, const std::string *savedRoot = nullptr)
{
    // Probe the entry itself. Sharing violations, permissions and offline
    // exports must not retire handles. Never hold the table lock during I/O.
    if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES || !MissingName(GetLastError())) return false;
    FileIdentity identity;
    if (savedRoot) return !savedRoot->empty() && ReadFileIdentity(savedRoot->c_str(), identity);
    const auto root = ExportRootFor(path);
    return !root.empty() && ReadFileIdentity(root.c_str(), identity);
}

void CFileTable::RetireMissing(const unsigned char *handle, const std::string &path)
{
    if (ConfirmMissing(path)) RetireIfUnchanged(handle, path);
}

void CFileTable::RetireIfUnchanged(const unsigned char *handle, const std::string &path, bool deferred)
{
    unsigned int id;
    memcpy(&id, handle, sizeof(id));
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    auto *node = GetItemByID(id);
    // During the probe a rename may have preserved the generation, or a
    // new object may have taken the same slot. Check both name and handle.
    // A name can also disappear and return with the same identity. A
    // successful lookup since sampling supersedes the deferred observation.
    if (node && !(deferred && node->data.revalidated) && !memcmp(handle, node->data.handle, kHandleSize) &&
        g_FileTree.FindFileItemForPath(path.c_str()) == node) {
        RemoveItem(path.c_str());
        // A confirmed host deletion merits a short burst of closer checks.
        m_probeDelay = 0;
        m_sweepRemaining = 32;
    }
}

static ULONGLONG SweepTicks(bool completed = false)
{
#ifdef WINNFSD_TABLE_TEST
    extern ULONGLONG NfsTestSweepTicks(bool);
    return NfsTestSweepTicks(completed);
#else
    (void)completed;
    return GetTickCount64();
#endif
}

static constexpr ULONGLONG kSweepPauseMs = 1000;

static ULONGLONG SweepBackoff(ULONGLONG started)
{
    const auto finished = SweepTicks(true);
    return finished - started >= 32 ? finished + kSweepPauseMs : 0;
}

bool IsUncPath(const std::string &path)
{
    return path.compare(0, 2, "\\\\") == 0 &&
        (path.compare(0, 4, "\\\\?\\") != 0 || !_strnicmp(path.c_str(), "\\\\?\\UNC\\", 8));
}

#ifdef WINNFSD_TABLE_TEST
void NfsTestTableSizes(size_t &occupied, size_t &freeSlots, size_t &capacity)
{
    std::lock_guard<std::recursive_mutex> lock(g_FileTable.m_mutex);
    freeSlots = g_FileTable.m_freeSlots.size();
    occupied = g_FileTable.m_items.size() - freeSlots;
    capacity = g_FileTable.m_items.capacity();
}

bool NfsTestWaitForSweep()
{
    std::lock_guard<std::mutex> lock(g_FileTable.m_sweepMutex);
    auto &task = g_FileTable.m_remoteSweep;
    return task.valid() && task.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
}
#endif

void CFileTable::SweepMissing()
{
    // Optional reclamation must not queue other lookups behind a slow share.
    std::unique_lock<std::mutex> sweep(m_sweepMutex, std::try_to_lock);
    if (!sweep) return;
    if (m_remoteSweep.valid()) {
        if (m_remoteSweep.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
        RemoteSweep result;
        try {
            result = m_remoteSweep.get();
        } catch (const std::system_error &) {
            // A failed speculative read supplies no evidence for retirement.
            // get() has consumed the future, so another batch can run later.
            m_sweepAfter = SweepTicks() + kSweepPauseMs;
            return;
        }
        // Only this sweep advances the cursor. Return the unexamined
        // second slot if the first probe exhausted the time budget.
        if (result.retryLast) --m_sweepCursor;
        for (const auto &item : result.probes)
            if (item.missing) RetireIfUnchanged(item.handle, item.path, true);
        m_sweepAfter = result.after;
    }
    if (SweepTicks() < m_sweepAfter) return;
    RemoteSweep batch;
    bool remote = false;
    for (auto &item : batch.probes) {
        {
            std::lock_guard<std::recursive_mutex> lock(m_mutex);
            if (m_items.size() - m_freeSlots.size() < 256) break;
            if (m_probeDelay) {
                --m_probeDelay;
                break;
            }
            // Avoid two extra metadata calls per file on a cold listing.
            // Sample once per 16 additions until a missing entry is found.
            if (m_sweepRemaining) --m_sweepRemaining;
            else m_probeDelay = 16;
            if (m_sweepCursor == m_items.size()) m_sweepCursor = 0;
            auto *node = m_items[m_sweepCursor++];
            if (!node) continue;
            memcpy(item.handle, node->data.handle, sizeof(item.handle));
            g_FileTree.GetNodeFullPath(node, item.path);
            remote = remote || IsUncPath(item.path);
#ifdef WINNFSD_TABLE_TEST
            extern bool NfsTestForceRemoteSweep;
            remote = remote || NfsTestForceRemoteSweep;
#endif
            if (remote) node->data.revalidated = false;
        }
        if (remote) {
            // The sampled entry may be on a different export than the new name.
            item.root = ExportRootFor(item.path);
            continue;
        }
        const auto started = SweepTicks();
        RetireMissing(item.handle, item.path);
        item.path.clear();
        m_sweepAfter = SweepBackoff(started);
        if (m_sweepAfter) return;
    }
    if (!remote) return;

    // At most one batch, with no queue. The worker owns only snapshots:
    // no tree pointers, namespace lock or references to process globals.
    // A later insertion applies the result after checking path and generation.
    try {
        m_remoteSweep = std::async(std::launch::async, [batch = std::move(batch)]() mutable {
            for (auto &item : batch.probes) {
                if (item.path.empty()) continue;
                if (batch.after) {
                    batch.retryLast = true;
                    break;
                }
                const auto started = SweepTicks();
                item.missing = ConfirmMissing(item.path, &item.root);
                batch.after = SweepBackoff(started);
            }
            return std::move(batch);
        });
    } catch (const std::system_error &) {
        // A failed worker launch must not fail the lookup or block on SMB.
        m_sweepAfter = SweepTicks() + kSweepPauseMs;
    }
}

NfsMetadata CFileTable::OpenByHandle(unsigned char *handle, std::string &path, OpenMode mode,
                                     NfsAccessProbe *probe)
{
    if (!handle) return {};
    unsigned int id;
    memcpy(&id, handle, sizeof(id));
    DWORD hint = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        auto *node = GetItemByID(id);
        if (!node || memcmp(handle, node->data.handle, kHandleSize) != 0) return {};
        hint = node->data.attributesHint;
        path.clear();
        g_FileTree.GetNodeFullPath(node, path);
    }
    FileIdentity identity;
    NfsMetadata entry;
#ifdef WINNFSD_RACE_TEST
    extern void NfsTestBeforeFileOpen(const char *, int);
    if (mode == OpenMode::Read) NfsTestBeforeFileOpen(path.c_str(), 6);
    if (mode == OpenMode::LinkSource) NfsTestBeforeFileOpen(path.c_str(), 15);
#endif
    if (probe) probe->attempted = probe->desired(hint);
    entry.file = OpenIdentity(path.c_str(), identity, entry.info, mode, &entry.error, probe);
    if (!entry) {
        if (MissingName(entry.error)) RetireMissing(handle, path);
        return entry;
    }
    // Sample before resolving the name so a rename during the sample forces
    // ACCESS to recheck the original path. No attributes escape on failure.
    if (probe) probe->sample(entry);
    const bool allowed = mode == OpenMode::InternalPath ||
        IsEntryAllowed(entry.file.get(), path, entry.info.dwFileAttributes, entry.error, probe);
    // Never carry a raw tree node across a blocking open. A retired slot may
    // already hold a newer generation, which this call must leave untouched.
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    auto *node = GetItemByID(id);
    if (!node || memcmp(handle, node->data.handle, kHandleSize) != 0) return {};
    if (!SameFileIdentity(node->data.identity, identity)) {
        if (g_FileTree.FindFileItemForPath(path.c_str()) == node) RemoveItem(path.c_str());
        return {};
    }
    if (!allowed) {
        NfsMetadata failed;
        failed.error = entry.error;
        return failed;
    }
    RevalidatePath(node);
    // A long-lived handle may see read-only changes without another LOOKUP.
    if (probe && node->data.attributesHint != entry.info.dwFileAttributes)
        node->data.attributesHint = entry.info.dwFileAttributes;
    return entry;
}

bool CFileTable::MatchesOpenHandle(unsigned char *handle, intptr_t nativeHandle, DWORD *error)
{
    if (error) *error = ERROR_SUCCESS;
    if (!handle || nativeHandle == -1) return false;
    unsigned int id;
    memcpy(&id, handle, sizeof(id));
    FileIdentity identity = {};
    if (!ReadHandleIdentity(reinterpret_cast<HANDLE>(nativeHandle), identity)) {
        if (error) *error = GetLastError();
        return false;
    }
    std::string requested;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        auto *node = GetItemByID(id);
        if (!node || memcmp(handle, node->data.handle, kHandleSize) != 0 ||
            !SameFileIdentity(node->data.identity, identity)) return false;
        RevalidatePath(node);
        g_FileTree.GetNodeFullPath(node, requested);
    }
    return IsOpenPathAllowed(reinterpret_cast<HANDLE>(nativeHandle), requested, error);
}

tree_node_<FILE_ITEM>* CFileTable::AddItem(const char *path)
{
    const uint64_t epoch = NfsServerEpoch();
    if (!epoch) return NULL;
    unsigned int id;
    uint64_t generation = 0;
    if (!m_freeSlots.empty()) {
        if (!m_nextGeneration) return NULL; // Never wrap back to a previously issued handle.
        id = m_freeSlots.back();
        m_freeSlots.pop_back();
        generation = m_nextGeneration++;
    } else {
        if (m_items.size() >= UINT_MAX) return NULL;
        id = static_cast<unsigned int>(m_items.size());
        m_items.push_back(nullptr);
    }
    m_items[id] = g_FileTree.AddItem(path);
    auto *handle = m_items[id]->data.handle;
    memcpy(handle, &id, sizeof(id));
    memcpy(handle + NFS_GENERATION_OFFSET, &generation, sizeof(generation));
    memcpy(handle + NFS_EPOCH_OFFSET, &epoch, sizeof(epoch));
    return m_items[id];
}

tree_node_<FILE_ITEM>* CFileTable::GetItemByID(unsigned int id)
{
    return id < m_items.size() ? m_items[id] : NULL;
}

void CFileTable::InvalidateSubtree(tree_node_<FILE_ITEM>* node)
{
    unsigned int id;
    memcpy(&id, node->data.handle, sizeof(id));
    if (GetItemByID(id) == node) {
        m_items[id] = nullptr;
        m_freeSlots.push_back(id);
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
    g_FileTree.RemoveItem(node);
    return true;
}

unsigned char *CFileTable::Mount(const char *path)
{
    if (!path) return nullptr;
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    // Separate aliases can expose a subtree before a wider root is mounted.
    // Reattach the existing nodes, retaining their slots and descendants.
    const auto root = ExportRootFor(path, RootSelection::Outermost);
    if (root.empty()) return nullptr;
    auto *rootHandle = FindOrAdd(root.c_str());
    if (!rootHandle) return nullptr;
    const auto nestedRoots = g_FileTree.RootsUnder(root);
    if (nestedRoots.empty() && root == path) return rootHandle;
    for (auto *node : nestedRoots) {
        const std::string nested(node->data.path);
        if (!EnsureParents(nested.c_str())) continue;
        g_FileTree.RenameItem(node, nested.c_str());
    }
    if (!EnsureParents(path)) return nullptr;
    return FindOrAdd(path);
}

bool CFileTable::EnsureParents(const char *path)
{
    // A subdirectory MOUNT or a direct rename may precede the parent's
    // first LOOKUP. Build the chain from the export root down.
    const auto root = ExportRootFor(path, RootSelection::Outermost);
    if (root.empty()) return true;
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    std::vector<std::string> missing;
    std::string parent(path);
    while (parent.size() > root.size()) {
        const auto separator = PathSeparator(parent);
        if (separator == std::string::npos) return false;
        parent.resize((std::max)(root.size(), separator));
        if (g_FileTree.FindFileItemForPath(parent.c_str())) break;
        missing.push_back(parent);
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it)
        if (!FindOrAdd(it->c_str())) return false;
    return true;
}

void CFileTable::RenameFile(const char *pathFrom, const char *pathTo, const FileIdentity &source)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    auto *node = g_FileTree.FindFileItemForPath(pathFrom);
    if (!node) return;
    if (!SameFileIdentity(node->data.identity, source)) {
        RemoveItem(pathFrom);
        return;
    }
    // NTFS can transfer the destination's creation time on replacement.
    // Refresh only the object that we just moved, never an unrelated file.
    FileIdentity moved;
    if (ReadFileIdentity(pathTo, moved) && SameFileIndex(source, moved))
        node->data.identity = moved;
    g_FileTree.RenameItem(node, pathTo);
    RevalidatePath(node);
}

// Keep the stored spelling as the tree key. A rename destination still
// needs an exact comparison to distinguish a case change from a hard link.
static bool FindEntry(const char *path, std::string *canonical)
{
    if (!path) return false;
    const size_t start = PathSeparator(path) + 1;
    const char *name = path + start;
    if (strpbrk(name, "*?<>\"")) return false;
    struct _finddata_t info;
    intptr_t search = _findfirst(path, &info);
    if (search == -1) return false;
    _findclose(search);
    if (strcmp(info.name, name) == 0) return true;
    if (!canonical || CompareStringA(LOCALE_INVARIANT, NORM_IGNORECASE, name, -1, info.name, -1) != CSTR_EQUAL)
        return false;
    canonical->replace(start, std::string::npos, info.name);
    return true;
}

bool FileExists(const char *path)
{
    return FindEntry(path, nullptr);
}

bool ResolveFileName(std::string &path)
{
    return FindEntry(path.c_str(), &path);
}

uint64_t GetFileID(const BY_HANDLE_FILE_INFORMATION &info)
{
    return (uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
}

uint64_t GetFileID(const char *path)
{
    FileIdentity identity;
    BY_HANDLE_FILE_INFORMATION info;
    auto file = OpenIdentity(path, identity, info);
    return file ? GetFileID(info) : 0;
}

uint64_t ParentDirectoryID(const std::string &path, uint64_t self)
{
    const auto root = ExportRootFor(path);
    if (root.empty() || path.size() <= root.size()) return self;
    const auto separator = PathSeparator(path);
    if (separator == std::string::npos) return self;
    const auto parent = path.substr(0, (std::max)(separator, root.size()));
    FileIdentity identity;
    BY_HANDLE_FILE_INFORMATION info;
    auto file = OpenIdentity(parent.c_str(), identity, info);
    return file && IsOpenPathAllowed(file.get(), parent) ? GetFileID(info) : self;
}

unsigned char *GetFileHandle(const char *path, FileIdentityCheck *check)
{
    return g_FileTable.GetHandleByPath(path, check);
}

std::shared_timed_mutex &NfsNamespaceMutex()
{
    static std::shared_timed_mutex names;
    return names;
}

unsigned char *GetMountHandle(const char *path)
{
    // Never install a mount between a filesystem rename and its tree update.
    std::shared_lock<std::shared_timed_mutex> names(NfsNamespaceMutex());
    return g_FileTable.Mount(path);
}

bool GetFilePath(unsigned char *handle, std::string &filePath)
{
    return static_cast<bool>(g_FileTable.OpenByHandle(handle, filePath, CFileTable::OpenMode::InternalPath));
}

NfsMetadata OpenNfsAttributes(unsigned char *handle, std::string &path, NfsAccessProbe *probe)
{
    return g_FileTable.OpenByHandle(handle, path, CFileTable::OpenMode::Attributes, probe);
}

NfsMetadata OpenNfsLinkSource(unsigned char *handle, std::string &path)
{
    return g_FileTable.OpenByHandle(handle, path, CFileTable::OpenMode::LinkSource);
}

NfsFile OpenNfsRead(unsigned char *handle, std::string &path)
{
    auto entry = g_FileTable.OpenByHandle(handle, path, CFileTable::OpenMode::Read);
    if (!entry.IsRegularFile()) return {};
    return std::move(entry.file);
}

NfsMetadata LookupNfsAttributes(const char *path, unsigned char *handle)
{
    NfsMetadata entry;
    auto *snapshot = g_FileTable.GetHandleByPath(path, nullptr, &entry);
    if (!snapshot) return {};
    memcpy(handle, snapshot, kHandleSize);
    return entry;
}

bool IsExpectedOpenFile(unsigned char *handle, intptr_t nativeHandle, DWORD *error)
{
    return g_FileTable.MatchesOpenHandle(handle, nativeHandle, error);
}

// MoveFileEx cannot replace a directory. Let the filesystem test emptiness
// and switch names in one operation, even when a host writer is active.
static DWORD ReplaceDirectory(const char *from, const char *to, const FileIdentity &expected)
{
#if defined(FILE_RENAME_FLAG_POSIX_SEMANTICS) && NTDDI_VERSION >= NTDDI_WIN10_RS1
    HANDLE raw = CreateFileA(from, DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (raw == INVALID_HANDLE_VALUE) return GetLastError();
    NfsFile source(raw);
    FileIdentity current;
    BY_HANDLE_FILE_INFORMATION info;
    if (!ReadIdentity(raw, current, info)) return GetLastError();
    if (!SameFileIdentity(current, expected) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_FILE_NOT_FOUND;

    const int count = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, to, -1, NULL, 0);
    if (!count) return GetLastError();
    const DWORD size = sizeof(FILE_RENAME_INFO) + (count - 1) * sizeof(WCHAR);
    auto storage = std::make_unique<unsigned char[]>(size);
    auto *rename = reinterpret_cast<FILE_RENAME_INFO *>(storage.get());
    rename->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    rename->FileNameLength = (count - 1) * sizeof(WCHAR);
    if (!MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, to, -1, rename->FileName, count))
        return GetLastError();
    if (SetFileInformationByHandle(raw, FileRenameInfoEx, rename, size)) return ERROR_SUCCESS;
    const DWORD error = GetLastError();
    if (error == ERROR_DIR_NOT_EMPTY) return ERROR_ALREADY_EXISTS;
    if (error == ERROR_INVALID_PARAMETER || error == ERROR_INVALID_FUNCTION) return ERROR_NOT_SUPPORTED;
    return error;
#else
    return ERROR_NOT_SUPPORTED;
#endif
}

unsigned long RenameDirectory(const char *pathFrom, const char *pathTo,
                              const std::function<bool(unsigned)> &wait)
{
    FileIdentity from = {}, to = {};
    // Compare the directory entries themselves, not their symlink targets.
    DWORD fromAttrs = 0, toAttrs = 0;
    if (!ReadFileIdentity(pathFrom, from, &fromAttrs))
        return ERROR_FILE_NOT_FOUND;
    DWORD flags = MOVEFILE_WRITE_THROUGH | MOVEFILE_REPLACE_EXISTING;
    const bool replacing = ReadFileIdentity(pathTo, to, &toAttrs);
    bool replaceDirectory = false;
    if (replacing && SameFileIdentity(from, to)) {
        // Two existing directory entries for the same object are a no-op.
        // If only the requested spelling is missing, Windows resolved the
        // destination through its case-insensitive lookup. Rename that entry.
        if (strcmp(pathFrom, pathTo) == 0 || FileExists(pathTo) ||
            CompareStringA(LOCALE_INVARIANT, NORM_IGNORECASE, pathFrom, -1, pathTo, -1) != CSTR_EQUAL)
            return ERROR_SUCCESS;
        flags = MOVEFILE_WRITE_THROUGH;
    } else if (replacing) {
        const DWORD kind = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT;
        const bool fromDir = (fromAttrs & kind) == FILE_ATTRIBUTE_DIRECTORY;
        const bool toDir = (toAttrs & kind) == FILE_ATTRIBUTE_DIRECTORY;
        if (fromDir != toDir) return ERROR_ALREADY_EXISTS;
        replaceDirectory = fromDir;
    }

    if (!g_FileTable.EnsureParents(pathTo)) return ERROR_PATH_NOT_FOUND;

    // Windows can briefly deny replacement after the destination was closed.
    // Retry only while both names still refer to the original objects.
    for (DWORD delay = 1; ; delay *= 2) {
        DWORD error;
        if (replaceDirectory) {
            error = ReplaceDirectory(pathFrom, pathTo, from);
            if (error == ERROR_SUCCESS) break;
        } else {
#ifdef WINNFSD_STORAGE_TEST
            extern BOOL NfsTestMoveFileEx(const char *, const char *, DWORD);
            if (NfsTestMoveFileEx(pathFrom, pathTo, flags)) break;
#else
            if (MoveFileExA(pathFrom, pathTo, flags)) break;
#endif
            error = GetLastError();
        }
        if (error != ERROR_ACCESS_DENIED || !replacing || !(flags & MOVEFILE_REPLACE_EXISTING) || delay > 16)
            return error;
        if (wait) {
            if (!wait(delay)) return error;
        } else Sleep(delay);
        FileIdentity current;
        if (!ReadFileIdentity(pathFrom, current) || !SameFileIdentity(from, current) ||
            !ReadFileIdentity(pathTo, current) || !SameFileIdentity(to, current))
            return error;
    }

    g_FileTable.RemoveItem(pathTo);
    g_FileTable.RenameFile(pathFrom, pathTo, from);
    return ERROR_SUCCESS;
}

#ifdef WINNFSD_STORAGE_TEST
extern BOOL NfsTestDeleteFile(const char *path);
static const auto DeleteEntryFile = NfsTestDeleteFile;
#else
static const auto DeleteEntryFile = DeleteFileA;
#endif

static DWORD RemoveEntry(const char *path, bool directory)
{
    if (directory ? RemoveDirectoryA(path) : DeleteEntryFile(path)) return ERROR_SUCCESS;
    const DWORD error = GetLastError();
    if (error != ERROR_ACCESS_DENIED) return error;

    // Keep the retry and any rollback on the same object, even across a rename.
    HANDLE raw = CreateFileA(path, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return error;
    NfsFile file(raw);
    FILE_BASIC_INFO info = {};
    if (!GetFileInformationByHandleEx(raw, FileBasicInfo, &info, sizeof(info))) return error;
    const DWORD attrs = info.FileAttributes;
    if (!(attrs & FILE_ATTRIBUTE_READONLY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) ||
        bool(attrs & FILE_ATTRIBUTE_DIRECTORY) != directory) return error;

    FILE_BASIC_INFO change = {};
    change.FileAttributes = attrs & ~FILE_ATTRIBUTE_READONLY;
    if (!change.FileAttributes) change.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    if (!SetFileInformationByHandle(raw, FileBasicInfo, &change, sizeof(change))) return error;
    FILE_DISPOSITION_INFO disposition = {TRUE};
    if (SetFileInformationByHandle(raw, FileDispositionInfo, &disposition, sizeof(disposition)))
        return ERROR_SUCCESS;
    const DWORD failure = GetLastError();
    change.FileAttributes = attrs;
    if (!SetFileInformationByHandle(raw, FileBasicInfo, &change, sizeof(change))) return GetLastError();
    return failure;
}

DWORD RemoveFile(const char *path)
{
    const DWORD error = RemoveEntry(path, false);
    if (!error) g_FileTable.RemoveItem(path);
    return error;
}

DWORD RemoveFolder(const char *path)
{
    const DWORD error = RemoveEntry(path, true);
    if (error) return error;
    const std::string directory(path);
    g_FileTable.RemoveItem((directory + "\\.").c_str());
    g_FileTable.RemoveItem((directory + "\\..").c_str());
    g_FileTable.RemoveItem(path);
    return 0;
}

void RemovePathFromFileTable(char *path)
{
    g_FileTable.RemoveItem(path);
}
