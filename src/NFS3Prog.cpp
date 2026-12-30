#pragma comment(lib, "Shlwapi.lib")
#include "NFSProg.h"
#include "FileTable.h"
#ifdef WINNFSD_PROFILE
#include "../tests/benchmarks/profile.h"
#endif
#include "conv.h"
static_assert(sizeof(FILE_ITEM::handle) == NFS3_FHSIZE, "File table and NFS handle sizes must match");
#include <string.h>
#include <io.h>
#include <assert.h>
#include <algorithm>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <windows.h>
#include <winternl.h>
#pragma comment(lib, "ntdll.lib")
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#include <time.h>
#include "shlwapi.h"

enum
{
    NFSPROC3_NULL = 0,
    NFSPROC3_GETATTR = 1,
    NFSPROC3_SETATTR = 2,
    NFSPROC3_LOOKUP = 3,
    NFSPROC3_ACCESS = 4,
    NFSPROC3_READLINK = 5,
    NFSPROC3_READ = 6,
    NFSPROC3_WRITE = 7,
    NFSPROC3_CREATE = 8,
    NFSPROC3_MKDIR = 9,
    NFSPROC3_SYMLINK = 10,
    NFSPROC3_MKNOD = 11,
    NFSPROC3_REMOVE = 12,
    NFSPROC3_RMDIR = 13,
    NFSPROC3_RENAME = 14,
    NFSPROC3_LINK = 15,
    NFSPROC3_READDIR = 16,
    NFSPROC3_READDIRPLUS = 17,
    NFSPROC3_FSSTAT = 18,
    NFSPROC3_FSINFO = 19,
    NFSPROC3_PATHCONF = 20,
    NFSPROC3_COMMIT = 21
};

enum
{
    NFS3_OK = 0,
    NFS3ERR_PERM = 1,
    NFS3ERR_NOENT = 2,
    NFS3ERR_IO = 5,
    NFS3ERR_NXIO = 6,
    NFS3ERR_ACCES = 13,
    NFS3ERR_EXIST = 17,
    NFS3ERR_XDEV = 18,
    NFS3ERR_NODEV = 19,
    NFS3ERR_NOTDIR = 20,
    NFS3ERR_ISDIR = 21,
    NFS3ERR_INVAL = 22,
    NFS3ERR_FBIG = 27,
    NFS3ERR_NOSPC = 28,
    NFS3ERR_ROFS = 30,
    NFS3ERR_MLINK = 31,
    NFS3ERR_NAMETOOLONG = 63,
    NFS3ERR_NOTEMPTY = 66,
    NFS3ERR_DQUOT = 69,
    NFS3ERR_STALE = 70,
    NFS3ERR_REMOTE = 71,
    NFS3ERR_BADHANDLE = 10001,
    NFS3ERR_NOT_SYNC = 10002,
    NFS3ERR_BAD_COOKIE = 10003,
    NFS3ERR_NOTSUPP = 10004,
    NFS3ERR_TOOSMALL = 10005,
    NFS3ERR_SERVERFAULT = 10006,
    NFS3ERR_BADTYPE = 10007,
    NFS3ERR_JUKEBOX = 10008
};

enum
{
    NF3REG = 1,
    NF3DIR = 2,
    NF3BLK = 3,
    NF3CHR = 4,
    NF3LNK = 5,
    NF3SOCK = 6,
    NF3FIFO = 7
};

enum
{
    ACCESS3_READ = 0x0001,
    ACCESS3_LOOKUP = 0x0002,
    ACCESS3_MODIFY = 0x0004,
    ACCESS3_EXTEND = 0x0008,
    ACCESS3_DELETE = 0x0010,
    ACCESS3_EXECUTE = 0x0020
};

enum
{
    FSF3_LINK = 0x0001,
    FSF3_SYMLINK = 0x0002,
    FSF3_HOMOGENEOUS = 0x0008,
    FSF3_CANSETTIME = 0x0010
};

enum
{
    UNSTABLE = 0,
    DATA_SYNC = 1,
    FILE_SYNC = 2
};

enum
{
    DONT_CHANGE = 0,
    SET_TO_SERVER_TIME = 1,
    SET_TO_CLIENT_TIME = 2
};

enum
{
    UNCHECKED = 0,
    GUARDED = 1,
    EXCLUSIVE = 2
};

opaque::opaque(uint32 len)
{
    SetSize(len);
}

void opaque::SetSize(uint32 len)
{
    contents = std::make_unique<unsigned char[]>(len);
    length = len;
}

void opaque::SetActualLength(uint32 len)
{
    length = len;
}

nfs_fh3::nfs_fh3() : opaque(NFS3_FHSIZE)
{
}

nfs_fh3::~nfs_fh3()
{
}

filename3::filename3() : opaque()
{
    name = NULL;
}

filename3::~filename3()
{
}

void filename3::SetSize(uint32 len)
{
    opaque::SetSize(len + 1);
    length = len;
    name = reinterpret_cast<char *>(contents.get());
}

void filename3::Set(const char *str)
{
    SetSize(static_cast<uint32>(strlen(str)));
    strcpy_s(name, length + 1, str);
}

nfspath3::nfspath3() : opaque()
{
    path = NULL;
}

nfspath3::~nfspath3()
{
}

void nfspath3::SetSize(uint32 len)
{
    opaque::SetSize(len + 1);
    length = len;
    path = reinterpret_cast<char *>(contents.get());
}

void nfspath3::Set(char *str)
{
    SetSize(static_cast<uint32>(strlen(str)));
    strcpy_s(path, length + 1, str);
}

typedef nfsstat3(CNFS3Prog::*PPROC)(void);

#ifdef WINNFSD_RACE_TEST
extern void NfsTestBeforeFileOpen(const char *path, int procedure);
#endif

CNFS3Prog::CNFS3Prog() : m_ownedCache(new DirectoryCache), m_cache(*m_ownedCache)
{
    m_nUID = m_nGID = 0;
}

void CNFS3Prog::SetUserID(unsigned int nUID, unsigned int nGID)
{
    m_nUID = nUID;
    m_nGID = nGID;
}

int CNFS3Prog::Process(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam)
{
    const unsigned proc = pParam->nProc;
    // Every overlapping call owns its stream pointers, arguments and result.
    CNFS3Prog request(m_cache);
    request.SetUserID(m_nUID, m_nGID);
    request.SetLogOn(m_bLogOn);
    if (proc == NFSPROC3_SETATTR || (proc >= NFSPROC3_CREATE && proc <= NFSPROC3_LINK)) {
        std::unique_lock<std::shared_timed_mutex> names(NfsNamespaceMutex());
        if (proc != NFSPROC3_RENAME) return request.ProcessRequest(pInStream, pOutStream, pParam);

        ProcessParam rename = *pParam;
        rename.retryDelay = [&](unsigned delay) {
            names.unlock();
            if (pParam->retryDelay) pParam->retryDelay(delay);
            else Sleep(delay);
            names.lock();
        };
        return request.ProcessRequest(pInStream, pOutStream, &rename);
    }
    std::shared_lock<std::shared_timed_mutex> names(NfsNamespaceMutex());
    return request.ProcessRequest(pInStream, pOutStream, pParam);
}

int CNFS3Prog::ProcessRequest(IInputStream *pInStream, IOutputStream *pOutStream, ProcessParam *pParam)
{
    static PPROC pf[] = { 
        &CNFS3Prog::ProcedureNULL, &CNFS3Prog::ProcedureGETATTR, &CNFS3Prog::ProcedureSETATTR, 
        &CNFS3Prog::ProcedureLOOKUP, &CNFS3Prog::ProcedureACCESS, &CNFS3Prog::ProcedureREADLINK, 
        &CNFS3Prog::ProcedureREAD, &CNFS3Prog::ProcedureWRITE, &CNFS3Prog::ProcedureCREATE, 
        &CNFS3Prog::ProcedureMKDIR, &CNFS3Prog::ProcedureSYMLINK, &CNFS3Prog::ProcedureMKNOD, 
        &CNFS3Prog::ProcedureREMOVE, &CNFS3Prog::ProcedureRMDIR, &CNFS3Prog::ProcedureRENAME, 
        &CNFS3Prog::ProcedureLINK, &CNFS3Prog::ProcedureREADDIR, &CNFS3Prog::ProcedureREADDIRPLUS,
        &CNFS3Prog::ProcedureFSSTAT, &CNFS3Prog::ProcedureFSINFO, &CNFS3Prog::ProcedurePATHCONF,
        &CNFS3Prog::ProcedureCOMMIT
    };

    nfsstat3 stat = NULL;

    if (m_bLogOn) {
        struct tm current;
        time_t now = time(NULL);
        localtime_s(&current, &now);
        PrintLog("[%02d:%02d:%02d] NFS ", current.tm_hour, current.tm_min, current.tm_sec);
    }

    if (pParam->nProc >= sizeof(pf) / sizeof(PPROC)) {
        ProcedureNOIMP();
        PrintLog("\n");

        return PRC_NOTIMP;
    }

    m_pInStream = pInStream;
    m_pOutStream = pOutStream;
    m_pParam = pParam;
    m_nResult = PRC_OK;

    try {
        stat = (this->*pf[pParam->nProc])();
    } catch (const std::runtime_error& re) {
        m_nResult = PRC_FAIL;
        PrintLog("Runtime error: ");
        PrintLog(re.what());
    } catch (const std::exception& ex) {
        m_nResult = PRC_FAIL;
        PrintLog("Exception: ");
        PrintLog(ex.what());
    } catch (...) {
        m_nResult = PRC_FAIL;
        PrintLog("Unknown failure: Possible memory corruption");
    }

    PrintLog(" ");

    if (stat != NULL) {
        switch (stat) {
            case NFS3_OK:
                PrintLog("OK");
                break;
            case NFS3ERR_PERM:
                PrintLog("PERM");
                break;
            case NFS3ERR_NOENT:
                PrintLog("NOENT");
                break;
            case NFS3ERR_IO:
                PrintLog("IO");
                break;
            case NFS3ERR_NXIO:
                PrintLog("NXIO");
                break;
            case NFS3ERR_ACCES:
                PrintLog("ACCESS");
                break;
            case NFS3ERR_EXIST:
                PrintLog("EXIST");
                break;
            case NFS3ERR_XDEV:
                PrintLog("XDEV");
                break;
            case NFS3ERR_NODEV:
                PrintLog("NODEV");
                break;
            case NFS3ERR_NOTDIR:
                PrintLog("NOTDIR");
                break;
            case NFS3ERR_ISDIR:
                PrintLog("ISDIR");
                break;
            case NFS3ERR_INVAL:
                PrintLog("INVAL");
                break;
            case NFS3ERR_FBIG:
                PrintLog("FBIG");
                break;
            case NFS3ERR_NOSPC:
                PrintLog("NOSPC");
                break;
            case NFS3ERR_ROFS:
                PrintLog("ROFS");
                break;
            case NFS3ERR_MLINK:
                PrintLog("MLINK");
                break;
            case NFS3ERR_NAMETOOLONG:
                PrintLog("NAMETOOLONG");
                break;
            case NFS3ERR_NOTEMPTY:
                PrintLog("NOTEMPTY");
                break;
            case NFS3ERR_DQUOT:
                PrintLog("DQUOT");
                break;
            case NFS3ERR_STALE:
                PrintLog("STALE");
                break;
            case NFS3ERR_REMOTE:
                PrintLog("REMOTE");
                break;
            case NFS3ERR_BADHANDLE:
                PrintLog("BADHANDLE");
                break;
            case NFS3ERR_NOT_SYNC:
                PrintLog("NOT_SYNC");
                break;
            case NFS3ERR_BAD_COOKIE:
                PrintLog("BAD_COOKIE");
                break;
            case NFS3ERR_NOTSUPP:
                PrintLog("NOTSUPP");
                break;
            case NFS3ERR_TOOSMALL:
                PrintLog("TOOSMALL");
                break;
            case NFS3ERR_SERVERFAULT:
                PrintLog("SERVERFAULT");
                break;
            case NFS3ERR_BADTYPE:
                PrintLog("BADTYPE");
                break;
            case NFS3ERR_JUKEBOX:
                PrintLog("JUKEBOX");
                break;
            default:
                assert(false);
                break;
        }
    }

    PrintLog("\n");

    return m_nResult;
}

nfsstat3 CNFS3Prog::ProcedureNULL(void)
{
    PrintLog("NULL");
    return NFS3_OK;
}

nfsstat3 CNFS3Prog::ProcedureGETATTR(void)
{
    nfs_fh3 object;
    fattr3 obj_attributes;

    PrintLog("GETATTR");
    Read(&object);
    nfsstat3 stat = RequestAttributes(object, obj_attributes);

    Write(&stat);

    if (stat == NFS3_OK) {
        Write(&obj_attributes);
    }

    return stat;
}

static nfsstat3 FileError(DWORD error);
static void FillWcc(HANDLE file, BY_HANDLE_FILE_INFORMATION &info, wcc_attr &attrs);
static bool QueryFileAttributes(HANDLE file, BY_HANDLE_FILE_INFORMATION &info, wcc_attr &attrs);

// A missing name during a handle-based open means the handle has gone stale.
static nfsstat3 HandleOpenError(DWORD error)
{
    if (!error) return NFS3ERR_STALE; // Rejected identity, no Windows I/O failure.
    const auto status = FileError(error);
    return status == NFS3ERR_NOENT ? NFS3ERR_STALE : status;
}

static nfsstat3 HandleStatus(const NfsMetadata &entry)
{
    return entry ? NFS3_OK : HandleOpenError(entry.error);
}

static nfsstat3 CheckOpenFile(const nfs_fh3 &object, HANDLE file)
{
    DWORD error;
    if (IsExpectedOpenFile(object.contents.get(), reinterpret_cast<intptr_t>(file), &error)) return NFS3_OK;
    return HandleOpenError(error);
}

static bool ValidSetTime(time_how how, const nfstime3 &time)
{
    return how <= SET_TO_CLIENT_TIME && (how != SET_TO_CLIENT_TIME || time.nseconds < 1000000000);
}

static constexpr ULONGLONG kUnixEpoch = 116444736000000000ULL;
static constexpr ULONGLONG kFileTimeTicksPerSecond = 10000000;

static FILETIME NfsTimeToFileTime(const nfstime3 &time)
{
    const ULONGLONG ticks = kUnixEpoch + time.seconds * kFileTimeTicksPerSecond + time.nseconds / 100;
    return {static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
}

static bool ValidTimes(const sattr3 &attrs)
{
    return ValidSetTime(attrs.atime.set_it, attrs.atime.atime) &&
           ValidSetTime(attrs.mtime.set_it, attrs.mtime.mtime);
}

static nfsstat3 SetRequestedTimes(HANDLE file, const sattr3 &attrs)
{
    const auto &atime = attrs.atime;
    const auto &mtime = attrs.mtime;
    if (atime.set_it == DONT_CHANGE && mtime.set_it == DONT_CHANGE) return NFS3_OK;

    FILETIME now = {};
    if (atime.set_it == SET_TO_SERVER_TIME || mtime.set_it == SET_TO_SERVER_TIME) GetSystemTimeAsFileTime(&now);
    const FILETIME access = atime.set_it == SET_TO_CLIENT_TIME ? NfsTimeToFileTime(atime.atime) : now;
    const FILETIME modified = mtime.set_it == SET_TO_CLIENT_TIME ? NfsTimeToFileTime(mtime.mtime) : now;
#ifdef WINNFSD_STORAGE_TEST
    extern bool NfsTestFailSetTime();
    if (NfsTestFailSetTime()) return NFS3ERR_IO;
#endif
    if (!SetFileTime(file, NULL, atime.set_it == DONT_CHANGE ? NULL : &access,
                     mtime.set_it == DONT_CHANGE ? NULL : &modified)) return FileError(GetLastError());
    return NFS3_OK;
}

static nfsstat3 ChangeFileAttributes(HANDLE file, const sattr3 &attrs, DWORD fileFlags)
{
    if (!ValidTimes(attrs) || (attrs.size.set_it && ((fileFlags & FILE_ATTRIBUTE_REPARSE_POINT) ||
        attrs.size.size > 0x7fffffffffffffffULL))) return NFS3ERR_INVAL;

    if (attrs.mode.set_it) {
        // Preserve the server's permissive mode policy without rewriting file times.
        FILE_BASIC_INFO info = {};
        info.FileAttributes = fileFlags & ~FILE_ATTRIBUTE_READONLY;
        if (!info.FileAttributes) info.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        if (!SetFileInformationByHandle(file, FileBasicInfo, &info, sizeof(info))) return NFS3ERR_IO;
    }
    if (attrs.size.set_it) {
        FILE_END_OF_FILE_INFO info;
        info.EndOfFile.QuadPart = static_cast<LONGLONG>(attrs.size.size);
        if (!SetFileInformationByHandle(file, FileEndOfFileInfo, &info, sizeof(info))) return NFS3ERR_IO;
    }
    // Apply requested times after resizing so the resize cannot overwrite mtime.
    return SetRequestedTimes(file, attrs);
}

nfsstat3 CNFS3Prog::ProcedureSETATTR(void)
{
    std::string path;
    sattr3 new_attributes = {};
    sattrguard3 guard = {};
    wcc_data obj_wcc = {};
    nfsstat3 stat;
    nfs_fh3 requestHandle;

    PrintLog("SETATTR");
    stat = GetPath(path, requestHandle);
    const char* cStr = path.c_str();
    Read(&new_attributes);
    Read(&guard);
#ifdef WINNFSD_RACE_TEST
    if (stat == NFS3_OK) NfsTestBeforeFileOpen(cStr, NFSPROC3_SETATTR);
#endif
    if (stat == NFS3_OK) {
        DWORD access = FILE_READ_ATTRIBUTES;
        const bool changesMetadata = new_attributes.mode.set_it || new_attributes.mtime.set_it != DONT_CHANGE ||
                                     new_attributes.atime.set_it != DONT_CHANGE;
        if (changesMetadata) access |= FILE_WRITE_ATTRIBUTES;
        if (new_attributes.size.set_it) access |= FILE_WRITE_DATA;
        const bool guardedUpdate = guard.check && (changesMetadata || new_attributes.size.set_it);
        // An attributes-only handle does not impose Windows data sharing restrictions.
        if (guardedUpdate && !new_attributes.size.set_it) access |= FILE_READ_DATA;
        const DWORD share = guardedUpdate ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_WRITE;
        HANDLE file = CreateFileA(cStr, access, share,
            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (file == INVALID_HANDLE_VALUE) {
            stat = HandleOpenError(GetLastError());
        }
        else {
            std::unique_ptr<void, decltype(&CloseHandle)> closeFile(file, CloseHandle);
            BY_HANDLE_FILE_INFORMATION info;
            auto &before = obj_wcc.before.attributes;
            stat = CheckOpenFile(requestHandle, file);
            if (stat == NFS3_OK && !QueryFileAttributes(file, info, before)) stat = NFS3ERR_IO;
            if (stat == NFS3_OK) {
                obj_wcc.before.attributes_follow = true;
                if (guard.check && (guard.obj_ctime.seconds != before.ctime.seconds ||
                                    guard.obj_ctime.nseconds != before.ctime.nseconds)) stat = NFS3ERR_NOT_SYNC;
                else stat = ChangeFileAttributes(file, new_attributes, info.dwFileAttributes);
            }
        }
    }

    if (stat == NFS3ERR_STALE) obj_wcc = {};
    else if (!path.empty()) obj_wcc.after.attributes_follow = GetFileAttributesForNFS(cStr, &obj_wcc.after.attributes, &requestHandle);

    Write(&stat);
    Write(&obj_wcc);

    return stat;
}

nfsstat3 CNFS3Prog::ProcedureLOOKUP(void)
{
    nfs_fh3 object;
    post_op_attr obj_attributes = {};
    post_op_attr dir_attributes = {};

    PrintLog("LOOKUP");
    std::string dirName, fullPath;
    diropargs3 request;
    NfsMetadata directory;
#ifdef WINNFSD_PROFILE
    profile::Timer timer;
#endif
    nfsstat3 stat = ReadParent(dirName, fullPath, request, directory);
#ifdef WINNFSD_PROFILE
    profile::sample.parent += timer.lap();
#endif
    if (stat == NFS3_OK && !ResolveFileName(fullPath)) stat = NFS3ERR_NOENT;
#ifdef WINNFSD_PROFILE
    profile::sample.name += timer.lap();
#endif
    const char *path = fullPath.c_str();
    if (stat == NFS3_OK) {
#ifdef WINNFSD_RACE_TEST
        NfsTestBeforeFileOpen(path, NFSPROC3_LOOKUP);
#endif
        // LookupNfsAttributes validates the opened child before caching its handle.
        auto file = LookupNfsAttributes(path, object.contents.get());
        if (!file) stat = NFS3ERR_IO;
        else {
            PrintLog(" %s ", path);
            FillOpenAttributes(file, obj_attributes.attributes);
            obj_attributes.attributes_follow = true;
        }
    }

    // On failure, distinguish a missing or vanished entry from a denied path.
    if ((stat == NFS3ERR_NOENT || stat == NFS3ERR_IO) && !fullPath.empty() && !IsNfsPathAllowed(path, true))
        stat = NFS3ERR_ACCES;

    // Both LOOKUP replies carry post-op attributes of the original directory.
#ifdef WINNFSD_PROFILE
    profile::sample.child += timer.lap();
#endif
    if (stat != NFS3ERR_STALE && directory) RefreshAttributes(directory, dir_attributes);
#ifdef WINNFSD_PROFILE
    profile::sample.refresh += timer.lap();
#endif

    Write(&stat);

    if (stat == NFS3_OK) {
        Write(&object);
        Write(&obj_attributes);
    }

    Write(&dir_attributes);

    return stat;
}

struct AccessPlan
{
    struct Right { uint32 bits; DWORD access; };
    Right rights[5] = {};
    unsigned count = 0;
    uint32 bits = 0;
    DWORD mask = 0;
};

static AccessPlan PlanAccess(DWORD flags, uint32 requested)
{
    AccessPlan plan;
    auto add = [&](uint32 bits, DWORD access) {
        bits &= requested;
        if (!bits) return;
        plan.rights[plan.count++] = {bits, access};
        plan.bits |= bits;
        plan.mask |= access;
    };
    if (flags & FILE_ATTRIBUTE_REPARSE_POINT) {
        // READLINK uses the metadata handle. Never probe the link target.
        plan.bits = requested & ACCESS3_READ;
    } else if (flags & FILE_ATTRIBUTE_DIRECTORY) {
        add(ACCESS3_READ, FILE_LIST_DIRECTORY);
        add(ACCESS3_LOOKUP, FILE_TRAVERSE);
        add(ACCESS3_MODIFY, FILE_ADD_FILE | FILE_DELETE_CHILD);
        add(ACCESS3_EXTEND, FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY);
        add(ACCESS3_DELETE, FILE_DELETE_CHILD);
    } else {
        add(ACCESS3_READ, GENERIC_READ);
        if (!(flags & FILE_ATTRIBUTE_READONLY)) add(ACCESS3_MODIFY | ACCESS3_EXTEND, GENERIC_WRITE);
        add(ACCESS3_EXECUTE, FILE_EXECUTE);
        // RemoveEntry can clear the read-only attribute before deletion.
        add(ACCESS3_DELETE, DELETE | ((flags & FILE_ATTRIBUTE_READONLY) ? FILE_WRITE_ATTRIBUTES : 0));
    }
    return plan;
}

// ACCESS is advisory. Each later operation still opens the object with its own rights.
static uint32 GrantedAccess(const NfsMetadata &entry, const std::string &path,
                            uint32 requested, const NfsAccessProbe &initial, nfsstat3 &status)
{
    const auto plan = PlanAccess(entry.info.dwFileAttributes, requested);
    if (!plan.mask) return plan.bits;
    const bool checked = initial.sameName && initial.attempted == plan.mask;
    if (checked && initial.opened == plan.mask) return plan.bits;
    auto canOpen = [&](DWORD access) {
        if (status != NFS3_OK) return false;
        // ReOpenFile can reject directory handles. Keep the original open
        // and compare file IDs so a replacement cannot supply the grant.
#ifdef WINNFSD_PROFILE
        ++profile::sample.fallback;
#endif
#ifdef WINNFSD_STORAGE_TEST
        extern bool NfsTestDenyAccess(DWORD);
        if (NfsTestDenyAccess(access)) return false;
#endif
        HANDLE raw = CreateFileA(path.c_str(), access | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (raw == INVALID_HANDLE_VALUE) {
            const auto failure = HandleOpenError(GetLastError());
            if (failure != NFS3ERR_ACCES && failure != NFS3ERR_PERM) status = failure;
            return false;
        }
        NfsFile probe(raw);
        BY_HANDLE_FILE_INFORMATION info;
        if (!GetFileInformationByHandle(raw, &info)) {
            status = HandleOpenError(GetLastError());
            return false;
        }
        if (info.dwVolumeSerialNumber != entry.info.dwVolumeSerialNumber ||
            GetFileID(info) != GetFileID(entry.info)) {
            status = NFS3ERR_STALE;
            return false;
        }
        return true;
    };
    if (!checked && canOpen(plan.mask)) return plan.bits;
    uint32 granted = 0;
    for (unsigned i = 0; i < plan.count; ++i) {
        const auto right = plan.rights[i];
        if ((checked && (initial.opened & right.access) == right.access) ||
            (right.access != plan.mask && canOpen(right.access)))
            granted |= right.bits;
    }
    return granted;
}

nfsstat3 CNFS3Prog::ProcedureACCESS(void)
{
    nfs_fh3 object;
    uint32 access;
    post_op_attr obj_attributes = {};

    PrintLog("ACCESS");
    Read(&object);
    Read(&access);
    std::string path;
    NfsAccessProbe probe{
        [access](DWORD hint) { return PlanAccess(hint, access).mask; },
        [&](NfsMetadata &file) { FillOpenAttributes(file, obj_attributes.attributes); }
    };
    auto entry = OpenNfsAttributes(object.contents.get(), path, &probe);
    nfsstat3 stat = HandleStatus(entry);
    if (entry) {
        PrintLog(" %s ", path.c_str());
        access = GrantedAccess(entry, path, access, probe, stat);
        obj_attributes.attributes_follow = stat == NFS3_OK;
    }

    Write(&stat);
    Write(&obj_attributes);

    if (stat == NFS3_OK) {
        Write(&access);
    }

    return stat;
}

// MS-FSCC NFS_SPECFILE_LNK stores the client's target as UTF-16 without a NUL.
// Unlike a Windows symlink this is interpreted only by the NFS client.
static constexpr uint64_t kNfsLink = 0x014B4E4C;
struct NfsLinkBuffer {
    DWORD tag;
    WORD length, reserved;
    uint64_t type;
    WCHAR target[MAXPATHLEN];
};

static nfsstat3 ReadNfsLink(const REPARSE_DATA_BUFFER *buffer, DWORD bytes, nfspath3 &data)
{
    NfsLinkBuffer link;
    const size_t header = offsetof(NfsLinkBuffer, target);
    if (bytes <= header || bytes > sizeof(link) || bytes % sizeof(WCHAR) ||
        buffer->ReparseDataLength != bytes - 8) return NFS3ERR_IO;
    memcpy(&link, buffer, bytes);
    if (link.type != kNfsLink) return NFS3ERR_INVAL;
    std::wstring target(link.target, (bytes - header) / sizeof(WCHAR));
    std::string encoded;
    if (target.find(L'\0') != std::wstring::npos || !EncodeLinkTarget(target, encoded) ||
        encoded.size() > MAXPATHLEN) return NFS3ERR_IO;
    data.Set(&encoded[0]);
    return NFS3_OK;
}

static nfsstat3 ReadLinkTarget(HANDLE file, const char *path, nfspath3 &data)
{
    auto storage = std::make_unique<unsigned char[]>(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    DWORD bytes = 0;
#ifdef WINNFSD_STORAGE_TEST
    extern BOOL NfsTestReadReparse(HANDLE, void *, DWORD, DWORD *);
    const BOOL ok = NfsTestReadReparse(file, storage.get(), MAXIMUM_REPARSE_DATA_BUFFER_SIZE, &bytes);
#else
    const BOOL ok = DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0,
                                    storage.get(), MAXIMUM_REPARSE_DATA_BUFFER_SIZE, &bytes, NULL);
#endif
    const size_t header = FIELD_OFFSET(REPARSE_DATA_BUFFER, GenericReparseBuffer.DataBuffer);
    if (!ok || bytes < header) return NFS3ERR_IO;
    const auto *reparse = reinterpret_cast<const REPARSE_DATA_BUFFER *>(storage.get());
    if (reparse->ReparseDataLength != bytes - header) return NFS3ERR_IO;
    if (reparse->ReparseTag == IO_REPARSE_TAG_NFS) return ReadNfsLink(reparse, bytes, data);

    const bool symlink = reparse->ReparseTag == IO_REPARSE_TAG_SYMLINK;
    if (!symlink && reparse->ReparseTag != IO_REPARSE_TAG_MOUNT_POINT) return NFS3ERR_INVAL;
    const size_t base = symlink ?
        FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer) :
        FIELD_OFFSET(REPARSE_DATA_BUFFER, MountPointReparseBuffer.PathBuffer);
    if (bytes < base) return NFS3ERR_IO;

    const auto &symbol = reparse->SymbolicLinkReparseBuffer;
    const auto &mount = reparse->MountPointReparseBuffer;
    const size_t offset = symlink ? symbol.PrintNameOffset : mount.SubstituteNameOffset;
    const size_t length = symlink ? symbol.PrintNameLength : mount.SubstituteNameLength;
    if (((offset | length) & 1) || offset > bytes - base || length > bytes - base - offset)
        return NFS3ERR_IO;
    const WCHAR *buffer = symlink ? symbol.PathBuffer : mount.PathBuffer;
    std::wstring target(buffer + offset / sizeof(WCHAR), length / sizeof(WCHAR));
    std::string encoded;
    if (!FormatLinkTarget(path, target, encoded) || encoded.size() > MAXPATHLEN) return NFS3ERR_IO;
    data.Set(&encoded[0]);
    return NFS3_OK;
}

nfsstat3 CNFS3Prog::ProcedureREADLINK(void)
{
    PrintLog("READLINK");
    nfs_fh3 object;
    Read(&object);
    std::string path;
    auto entry = OpenNfsAttributes(object.contents.get(), path);
    post_op_attr symlink_attributes = {};
    nfspath3 data;
    nfsstat3 stat = HandleStatus(entry);
    if (entry) {
        FillOpenAttributes(entry, symlink_attributes.attributes);
        symlink_attributes.attributes_follow = true;
        stat = symlink_attributes.attributes.type == NF3LNK
            ? ReadLinkTarget(entry.file.get(), path.c_str(), data) : NFS3ERR_INVAL;
    }

    Write(&stat);
    Write(&symlink_attributes);
    if (stat == NFS3_OK) Write(&data);
    return stat;
}

// A UDP request or reply must fit in one IPv4 datagram including RPC and XDR.
// Keep the preferred size on both transports and the existing TCP maximum.
static constexpr count3 kPreferredTransfer = 32 * 1024;
static count3 TransferLimit(const ProcessParam &param)
{
    return param.datagram ? kPreferredTransfer : 64 * 1024;
}

static nfsstat3 CheckTransferObject(const NfsMetadata &entry)
{
    if (!entry) return HandleStatus(entry);
    return entry.IsRegularFile() ? NFS3_OK : NFS3ERR_INVAL;
}

nfsstat3 CNFS3Prog::ProcedureREAD(void)
{
    std::string path;
    offset3 offset;
    count3 count;
    post_op_attr file_attributes = {};
    bool eof;
    opaque data;
    nfsstat3 stat;

    PrintLog("READ");
    nfs_fh3 requestHandle;
    Read(&requestHandle);
    Read(&offset);
    Read(&count);
    count = (std::min)(count, TransferLimit(*m_pParam));
    auto file = OpenNfsRead(requestHandle.contents.get(), path);
    stat = NFS3_OK;
    if (!file) {
        // A data open can fail for a live directory, link or inaccessible regular file.
        stat = CheckTransferObject(OpenNfsAttributes(requestHandle.contents.get(), path));
    }
    if (stat == NFS3ERR_STALE) PrintLog(" File handle is invalid ");
    else PrintLog(" %s ", path.c_str());
    if (stat == NFS3_OK && offset > 0x7fffffffffffffffULL) stat = NFS3ERR_INVAL;

    if (stat == NFS3_OK && !file) {
        HANDLE target = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (target == INVALID_HANDLE_VALUE) stat = HandleOpenError(GetLastError());
        else {
            file.reset(target);
            stat = CheckOpenFile(requestHandle, target);
        }
    }
    if (stat == NFS3_OK) {
        data.SetSize(count);
        LARGE_INTEGER position;
        position.QuadPart = static_cast<LONGLONG>(offset);
        DWORD bytes = 0;
        // Read only the requested range. A host writer may lock the very next byte.
        if (!SetFilePointerEx(file.get(), position, NULL, FILE_BEGIN) ||
            !ReadFile(file.get(), data.contents.get(), count, &bytes, NULL)) {
            stat = NFS3ERR_IO;
        } else {
            count = bytes;
            data.SetActualLength(count);
            // READ must report the size after the transfer, not at handle validation.
            BY_HANDLE_FILE_INFORMATION info;
            wcc_attr wcc;
            file_attributes.attributes_follow = QueryFileAttributes(file.get(), info, wcc);
            if (file_attributes.attributes_follow) {
                FillAttributes(&file_attributes.attributes, info, wcc);
                eof = offset + count >= wcc.size;
            } else {
                LARGE_INTEGER size;
                if (!GetFileSizeEx(file.get(), &size)) stat = NFS3ERR_IO;
                else eof = offset + count >= static_cast<offset3>(size.QuadPart);
            }
        }
    }

    if (stat != NFS3_OK && stat != NFS3ERR_STALE)
        file_attributes.attributes_follow = GetFileAttributesForNFS(path.c_str(), &file_attributes.attributes, &requestHandle);

    Write(&stat);
    Write(&file_attributes);

    if (stat == NFS3_OK) {
        Write(&count);
        Write(&eof);
        Write(&data);
    }

    return stat;
}

static nfsstat3 FileError(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return NFS3ERR_NOENT;
    case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: return NFS3ERR_ACCES;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return NFS3ERR_EXIST;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return NFS3ERR_NOSPC;
    case ERROR_NOT_SAME_DEVICE: return NFS3ERR_XDEV;
    case ERROR_DIR_NOT_EMPTY: return NFS3ERR_NOTEMPTY;
    case ERROR_WRITE_PROTECT: return NFS3ERR_ROFS;
    default: return NFS3ERR_IO;
    }
}

#ifdef WINNFSD_STORAGE_TEST
extern BOOL NfsTestWrite(HANDLE, const void *, DWORD, DWORD *, LPOVERLAPPED);
extern BOOL NfsTestFlush(HANDLE);
static const auto WriteBytes = NfsTestWrite;
static const auto FlushBytes = NfsTestFlush;
#else
static const auto WriteBytes = WriteFile;
static const auto FlushBytes = FlushFileBuffers;
#endif

static nfsstat3 WriteAndFlush(HANDLE file, const void *data, DWORD size, DWORD *completed = nullptr)
{
    DWORD written = 0;
#ifdef WINNFSD_PROFILE
    profile::Timer timer;
#endif
    if (!WriteBytes(file, data, size, &written, NULL)) return FileError(GetLastError());
#ifdef WINNFSD_PROFILE
    profile::sample.write += timer.lap();
#endif
    // A data WRITE can report a durable prefix. An EXCLUSIVE verifier needs every byte.
    if (!written || (!completed && written != size)) return NFS3ERR_IO;
    if (!FlushBytes(file)) return FileError(GetLastError());
#ifdef WINNFSD_PROFILE
    profile::sample.flush += timer.lap();
#endif
    if (completed) *completed = written;
    return NFS3_OK;
}

nfsstat3 CNFS3Prog::ProcedureWRITE(void)
{
    PrintLog("WRITE");
    std::string path;
    nfs_fh3 requestHandle;
    Read(&requestHandle);
    offset3 offset;
    count3 count;
    stable_how stable;
    opaque data;
    Read(&offset);
    Read(&count);
    Read(&stable);
    Read(&data);

    wcc_data file_wcc = {};
    auto entry = OpenNfsAttributes(requestHandle.contents.get(), path);
    nfsstat3 stat = CheckTransferObject(entry);
    if (entry) PrintLog(" %s ", path.c_str());
    else PrintLog(" File handle is invalid ");
    if (stat == NFS3_OK && (stable > FILE_SYNC || count != data.length ||
        offset > 0x7fffffffffffffffULL - count)) stat = NFS3ERR_INVAL;

    if (stat == NFS3_OK) {
        // Validate the entire XDR payload before acknowledging a short WRITE.
        count = (std::min)(count, TransferLimit(*m_pParam));
        const char *name = path.c_str();
        FillWcc(entry.file.get(), entry.info, file_wcc.before.attributes);
        file_wcc.before.attributes_follow = true;
        entry.file.reset();
#ifdef WINNFSD_RACE_TEST
        NfsTestBeforeFileOpen(name, NFSPROC3_WRITE);
#endif
        // Each request seeks on its own handle. Allow cooperating host writers
        // while keeping the file pinned against rename/delete through flush.
        HANDLE file = CreateFileA(name, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file == INVALID_HANDLE_VALUE) stat = HandleOpenError(GetLastError());
        else {
            stat = CheckOpenFile(requestHandle, file);
            if (stat == NFS3_OK && count) {
                LARGE_INTEGER position;
                position.QuadPart = static_cast<LONGLONG>(offset);
                if (!SetFilePointerEx(file, position, NULL, FILE_BEGIN)) stat = FileError(GetLastError());
                else {
                    DWORD completed = 0;
                    stat = WriteAndFlush(file, data.contents.get(), count, &completed);
                    if (stat == NFS3_OK) count = completed;
                }
            }
            if (!CloseHandle(file) && stat == NFS3_OK) stat = NFS3ERR_IO;
        }
        if (stat == NFS3ERR_STALE) file_wcc = {};
        else file_wcc.after.attributes_follow = GetFileAttributesForNFS(name, &file_wcc.after.attributes, &requestHandle);
    }

    Write(&stat);
    Write(&file_wcc);
    if (stat == NFS3_OK) {
        // RFC 1813 permits a stronger commitment than the client requested.
        stable = FILE_SYNC;
        writeverf3 verf = NfsServerEpoch();
        Write(&count);
        Write(&stable);
        Write(&verf);
    }
    return stat;
}

static const char kCreateVerifier[] = ":WinNFSd.CreateVerifier";

static nfsstat3 CheckExclusiveReplay(const std::string &path, createverf3 verifier, FileIdentity &created)
{
    HANDLE stream = CreateFileA((path + kCreateVerifier).c_str(), GENERIC_READ, FILE_SHARE_READ,
                                NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (stream == INVALID_HANDLE_VALUE) return NFS3ERR_EXIST;
    createverf3 saved;
    DWORD bytes = 0;
    LARGE_INTEGER length;
    bool match = GetFileSizeEx(stream, &length) && length.QuadPart == sizeof(saved) &&
                 ReadFile(stream, &saved, sizeof(saved), &bytes, NULL) &&
                 bytes == sizeof(saved) && saved == verifier;
    // The named stream belongs to the same file as the original CREATE.
    bool identified = match && ReadHandleIdentity(stream, created);
    CloseHandle(stream);
    if (!match) return NFS3ERR_EXIST;
    return identified ? NFS3_OK : NFS3ERR_IO;
}

static nfsstat3 ExclusiveError(DWORD error)
{
    if (error == ERROR_INVALID_NAME || error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION)
        return NFS3ERR_NOTSUPP;
    return FileError(error);
}

static nfsstat3 ExclusiveCreate(const std::string &path, createverf3 verifier, FileIdentity &created)
{
    if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        return CheckExclusiveReplay(path, verifier, created);

    // Stage on the same volume. Closing this handle (including on process
    // termination) unlinks only the staging name, even after publication.
    const std::string parent = path.substr(0, PathSeparator(path) + 1);
    uint64_t nonce;
    if (BCryptGenRandom(NULL, reinterpret_cast<PUCHAR>(&nonce), sizeof(nonce),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return NFS3ERR_IO;
    const std::string staging = parent + ".winnfsd-" + std::to_string(nonce) + ".tmp";
    const std::string marker = staging + kCreateVerifier;
    HANDLE file = CreateFileA(staging.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ,
                              NULL, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (file == INVALID_HANDLE_VALUE) return ExclusiveError(GetLastError());

    HANDLE stream = CreateFileA(marker.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, CREATE_NEW, 0, NULL);
    nfsstat3 stat;
    if (stream == INVALID_HANDLE_VALUE) stat = ExclusiveError(GetLastError());
    else {
        stat = WriteAndFlush(stream, &verifier, sizeof(verifier));
        if (!CloseHandle(stream) || !FlushBytes(file)) stat = NFS3ERR_IO;
    }

    // CreateHardLink never replaces a competing creator's directory entry.
    if (stat == NFS3_OK && !ReadHandleIdentity(file, created)) stat = NFS3ERR_IO;
    if (stat == NFS3_OK && !CreateHardLinkA(path.c_str(), staging.c_str(), NULL)) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
            stat = CheckExclusiveReplay(path, verifier, created);
        else stat = ExclusiveError(error);
    }
    if (!CloseHandle(file)) stat = NFS3ERR_IO;
    return stat;
}

#ifdef WINNFSD_STORAGE_TEST
extern HANDLE NfsTestOpenForCreate(const char *, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static const auto OpenForCreate = NfsTestOpenForCreate;
#else
static const auto OpenForCreate = CreateFileA;
#endif

static nfsstat3 CreateRegularFile(const std::string &path, const createhow3 &how, FileIdentity &created)
{
    if (how.mode == EXCLUSIVE) return ExclusiveCreate(path, how.verf, created);
    if (how.mode != GUARDED && how.mode != UNCHECKED) return NFS3ERR_INVAL;

    const auto &attrs = how.obj_attributes;
    const auto &size = attrs.size;
    if (!ValidTimes(attrs) || (size.set_it && size.size > 0x7fffffffffffffffULL))
        return NFS3ERR_INVAL;

    const DWORD disposition = how.mode == GUARDED ? CREATE_NEW : OPEN_ALWAYS;
    HANDLE file = INVALID_HANDLE_VALUE;
    bool canRollback = false;
    if (size.set_it || attrs.atime.set_it != DONT_CHANGE || attrs.mtime.set_it != DONT_CHANGE) {
        // Exclude other writers until initialization finishes. OPEN_ALWAYS reports
        // creation versus reuse through last-error, even on a successful open.
        file = OpenForCreate(path.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ, NULL,
                             disposition, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        const DWORD error = GetLastError();
        if (file != INVALID_HANDLE_VALUE) {
            canRollback = disposition == CREATE_NEW || error == ERROR_SUCCESS;
        } else if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) {
            return FileError(error);
        }
    }
    if (file == INVALID_HANDLE_VALUE) {
        // The export or a host writer may disallow DELETE. Retain ordinary
        // write access without ever attempting cleanup by name.
        DWORD share = FILE_SHARE_READ;
        if (how.mode == UNCHECKED && !size.set_it) share |= FILE_SHARE_WRITE;
        file = OpenForCreate(path.c_str(), GENERIC_WRITE, share, NULL,
                             disposition, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (file == INVALID_HANDLE_VALUE) return FileError(GetLastError());
    }

    nfsstat3 stat = NFS3_OK;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(file, &info)) stat = FileError(GetLastError());
    else if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) stat = NFS3ERR_EXIST;
    else if (size.set_it) {
        FILE_END_OF_FILE_INFO eof;
        eof.EndOfFile.QuadPart = static_cast<LONGLONG>(size.size);
        if (!SetFileInformationByHandle(file, FileEndOfFileInfo, &eof, sizeof(eof)))
            stat = FileError(GetLastError());
    }
    if (stat == NFS3_OK) stat = SetRequestedTimes(file, attrs);
    if (stat == NFS3_OK && !ReadHandleIdentity(file, created)) stat = NFS3ERR_IO;
    if (stat != NFS3_OK && canRollback) {
        FILE_DISPOSITION_INFO remove = {TRUE};
        if (!SetFileInformationByHandle(file, FileDispositionInfo, &remove, sizeof(remove))) stat = NFS3ERR_IO;
    }
    if (!CloseHandle(file) && stat == NFS3_OK) stat = NFS3ERR_IO;
    return stat;
}

void CNFS3Prog::RefreshAttributes(NfsMetadata &entry, post_op_attr &attributes)
{
    wcc_attr wcc;
    attributes.attributes_follow = QueryFileAttributes(entry.file.get(), entry.info, wcc);
    if (attributes.attributes_follow) FillAttributes(&attributes.attributes, entry.info, wcc);
}

nfsstat3 CNFS3Prog::WriteCreationResult(nfsstat3 status, post_op_fh3 &object, post_op_attr &attributes,
                                       NfsMetadata &parent, wcc_data &wcc)
{
    // Sample the original directory even if the host has replaced its name.
    RefreshAttributes(parent, wcc.after);
    Write(&status);
    if (status == NFS3_OK) {
        Write(&object);
        Write(&attributes);
    }
    Write(&wcc);
    return status;
}

nfsstat3 CNFS3Prog::ProcedureCREATE(void)
{
    createhow3 how = {};
    post_op_fh3 obj;
    post_op_attr obj_attributes;
    wcc_data dir_wcc;
    nfsstat3 stat;

    PrintLog("CREATE");
    std::string dirName, fullPath;
    diropargs3 request;
    NfsMetadata parent;
    stat = ReadDirectory(dirName, fullPath, request, parent);
    Read(&how);
    if (stat != NFS3_OK) return WriteDirectoryFailure(stat);

    FillWcc(parent.file.get(), parent.info, dir_wcc.before.attributes);
    dir_wcc.before.attributes_follow = true;

    FileIdentity created = {};
    stat = CreateRegularFile(fullPath, how, created);

    if (stat == NFS3_OK) {
        // UNCHECKED and an EXCLUSIVE replay may have opened an existing
        // directory entry. Use the same spelling as LOOKUP and RENAME.
        const bool named = how.mode == GUARDED || ResolveFileName(fullPath);
        const char *path = fullPath.c_str();
#ifdef WINNFSD_RACE_TEST
        NfsTestBeforeFileOpen(path, NFSPROC3_CREATE);
#endif
        FileIdentityCheck check = { created, false };
        obj.handle_follows = named && GetFileHandle(path, &obj.handle, &check);
        if (check.changed) stat = NFS3ERR_STALE;
        // Both post-op fields are optional when the successful CREATE cannot be re-read.
        obj_attributes.attributes_follow = obj.handle_follows &&
            GetFileAttributesForNFS(path, &obj_attributes.attributes, &obj.handle);
    }
    return WriteCreationResult(stat, obj, obj_attributes, parent, dir_wcc);
}

#ifdef WINNFSD_STORAGE_TEST
extern BOOL NfsTestCreateDirectory(const char *, LPSECURITY_ATTRIBUTES);
extern BOOL NfsTestCreateHardLink(const char *, const char *, LPSECURITY_ATTRIBUTES);
static const auto MakeDirectory = NfsTestCreateDirectory;
static const auto MakeHardLink = NfsTestCreateHardLink;
#else
static const auto MakeDirectory = CreateDirectoryA;
static const auto MakeHardLink = CreateHardLinkA;
#endif

static nfsstat3 NewEntryError(DWORD error)
{
    switch (error) {
    // MKDIR and LINK already resolved the parent and any source handle.
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return NFS3ERR_STALE;
    case ERROR_DIRECTORY: return NFS3ERR_NOTDIR;
    case ERROR_FILENAME_EXCED_RANGE: return NFS3ERR_NAMETOOLONG;
    case ERROR_TOO_MANY_LINKS: return NFS3ERR_MLINK;
    case ERROR_NOT_SUPPORTED: case ERROR_INVALID_FUNCTION: return NFS3ERR_NOTSUPP;
    default: return FileError(error);
    }
}

static nfsstat3 CreateTimedDirectory(const NfsMetadata &parent, const std::string &dirName,
                                     const filename3 &name, const sattr3 &attrs, NfsFile &created)
{
    // The WCC handle describes a junction itself. Create in its validated target.
    NfsFile target;
    if (parent.info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        DWORD error;
        target = OpenNfsDirectoryTarget(dirName, error);
        if (!target) return NewEntryError(error);
    }

    // CreateDirectoryA returns no handle. Reopening its path could timestamp
    // or remove a replacement. Create the validated component relative to its parent.
    WCHAR component[MAXNAMELEN];
    const int count = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, name.name,
                                          static_cast<int>(name.length), component, MAXNAMELEN);
    if (!count) return NFS3ERR_INVAL;
    const USHORT bytes = static_cast<USHORT>(count * sizeof(WCHAR));
    UNICODE_STRING child = {bytes, bytes, component};
    OBJECT_ATTRIBUTES object;
    InitializeObjectAttributes(&object, &child, OBJ_CASE_INSENSITIVE, target ? target.get() : parent.file.get(), NULL);
    HANDLE raw = NULL;
    auto create = [&](DWORD access) {
#ifdef WINNFSD_STORAGE_TEST
        extern bool NfsTestDenyMkdirDelete(DWORD);
        if (NfsTestDenyMkdirDelete(access)) return DWORD(ERROR_ACCESS_DENIED);
#endif
        IO_STATUS_BLOCK result;
        const NTSTATUS status = NtCreateFile(&raw, access | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES |
            SYNCHRONIZE, &object, &result, NULL, FILE_ATTRIBUTE_NORMAL,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_CREATE,
            FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
        return RtlNtStatusToDosError(status);
    };

    DWORD error = create(DELETE);
    const bool canRollback = error == ERROR_SUCCESS;
    if (error == ERROR_ACCESS_DENIED) error = create(0);
    if (error != ERROR_SUCCESS) return NewEntryError(error);
    NfsFile dir(raw);
    const auto status = SetRequestedTimes(raw, attrs);
    if (status == NFS3_OK) created = std::move(dir);
    else if (canRollback) {
        // Windows checks emptiness as part of disposition. Never remove children.
        FILE_DISPOSITION_INFO remove = {TRUE};
        if (!SetFileInformationByHandle(raw, FileDispositionInfo, &remove, sizeof(remove)) &&
            GetLastError() != ERROR_DIR_NOT_EMPTY) return NFS3ERR_IO;
    }
    return status;
}

// A host rename can change the name again before we finish the reply.
// Derive both optional fields from the same validated open.
void CNFS3Prog::CreatedEntry(const char *path, ftype3 type, post_op_fh3 &object, post_op_attr &attributes)
{
    auto entry = LookupNfsAttributes(path, object.handle.contents.get());
    if (!entry) return;
#ifdef WINNFSD_STORAGE_TEST
    extern void NfsTestAfterEntryHandle(const char *);
    NfsTestAfterEntryHandle(path);
#endif
    FillOpenAttributes(entry, attributes.attributes);
    if (attributes.attributes.type != type) return;
    object.handle_follows = true;
    attributes.attributes_follow = true;
}

nfsstat3 CNFS3Prog::ProcedureMKDIR(void)
{
    sattr3 attributes = {};
    post_op_fh3 obj = {};
    post_op_attr obj_attributes = {};
    wcc_data dir_wcc = {};
    nfsstat3 stat;

    PrintLog("MKDIR");

    std::string dirName, fullPath;
    diropargs3 request;
    NfsMetadata parent;
    stat = ReadDirectory(dirName, fullPath, request, parent);
    Read(&attributes);
    if (stat != NFS3_OK) return WriteDirectoryFailure(stat);
    const char *path = fullPath.c_str();

    FillWcc(parent.file.get(), parent.info, dir_wcc.before.attributes);
    dir_wcc.before.attributes_follow = true;
    NfsFile created;
    if (!ValidTimes(attributes)) stat = NFS3ERR_INVAL;
    else if (attributes.atime.set_it != DONT_CHANGE || attributes.mtime.set_it != DONT_CHANGE)
        stat = CreateTimedDirectory(parent, dirName, request.name, attributes, created);
    else if (!MakeDirectory(path, NULL)) stat = NewEntryError(GetLastError());
    if (stat == NFS3_OK) {
        CreatedEntry(path, NF3DIR, obj, obj_attributes);
        if (created && obj.handle_follows && CheckOpenFile(obj.handle, created.get()) != NFS3_OK) {
            obj.handle_follows = false;
            obj_attributes.attributes_follow = false;
        }
    }
    return WriteCreationResult(stat, obj, obj_attributes, parent, dir_wcc);
}

static nfsstat3 CreateNfsLink(const char *path, const std::string &target)
{
    NfsLinkBuffer link = {};
    const int count = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, target.data(),
                                         static_cast<int>(target.size()), link.target, MAXPATHLEN);
    if (!count) return NFS3ERR_INVAL;
    link.tag = IO_REPARSE_TAG_NFS;
    link.type = kNfsLink;
    link.length = static_cast<WORD>(sizeof(link.type) + count * sizeof(WCHAR));

    HANDLE raw = CreateFileA(path, GENERIC_WRITE | DELETE, 0, NULL, CREATE_NEW,
                             FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (raw == INVALID_HANDLE_VALUE) return FileError(GetLastError());
    NfsFile file(raw);
    DWORD written;
    if (DeviceIoControl(raw, FSCTL_SET_REPARSE_POINT, &link, 8 + link.length,
                        NULL, 0, &written, NULL)) return NFS3_OK;
    const DWORD error = GetLastError();
    // Discard only the object we created, even if its parent was renamed.
    FILE_DISPOSITION_INFO remove = {TRUE};
    if (!SetFileInformationByHandle(raw, FileDispositionInfo, &remove, sizeof(remove))) return NFS3ERR_IO;
    return error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION ? NFS3ERR_NOTSUPP : FileError(error);
}

static nfsstat3 CreateLink(const std::string &dir, const char *path, const std::string &target)
{
    if (target.empty() || target.find('\0') != std::string::npos) return NFS3ERR_INVAL;
    std::string native = target;
    std::replace(native.begin(), native.end(), '/', '\\');
    const DWORD attrs = GetFileAttributesA(JoinNfsPath(dir, native).c_str());
    const DWORD flags = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)
        ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
#ifdef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
    if (CreateSymbolicLinkA(path, native.c_str(), flags | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
        return NFS3_OK;
    if (GetLastError() == ERROR_INVALID_PARAMETER) // Older versions of Windows.
#endif
    {
        if (CreateSymbolicLinkA(path, native.c_str(), flags)) return NFS3_OK;
    }
    const DWORD error = GetLastError();
    if (error == ERROR_PRIVILEGE_NOT_HELD) return CreateNfsLink(path, target);
    return FileError(error);
}

nfsstat3 CNFS3Prog::ProcedureSYMLINK(void)
{
    PrintLog("SYMLINK");
    post_op_fh3 obj = {};
    post_op_attr obj_attributes = {};
    wcc_data dir_wcc = {};
    symlinkdata3 symlink;
    std::string dirName, fullPath;
    diropargs3 request;
    NfsMetadata parent;
    nfsstat3 stat = ReadDirectory(dirName, fullPath, request, parent);
    Read(&symlink);
    if (stat != NFS3_OK) return WriteDirectoryFailure(stat);
    if (symlink.symlink_data.length > MAXPATHLEN) return WriteDirectoryFailure(NFS3ERR_NAMETOOLONG);
    const char *path = fullPath.c_str();
    FillWcc(parent.file.get(), parent.info, dir_wcc.before.attributes);
    dir_wcc.before.attributes_follow = true;
    stat = CreateLink(dirName, path, std::string(symlink.symlink_data.path, symlink.symlink_data.length));
    if (stat == NFS3_OK) CreatedEntry(path, NF3LNK, obj, obj_attributes);
    return WriteCreationResult(stat, obj, obj_attributes, parent, dir_wcc);
}

nfsstat3 CNFS3Prog::ProcedureMKNOD(void)
{
    PrintLog("MKNOD");

    // Decode the selected XDR arm so a truncated call still fails at RPC level.
    diropargs3 where;
    ftype3 type;
    Read(&where);
    Read(&type);
    if (type == NF3BLK || type == NF3CHR || type == NF3SOCK || type == NF3FIFO) {
        sattr3 attrs;
        Read(&attrs);
        if (type == NF3BLK || type == NF3CHR) {
            uint32 majorNumber, minorNumber;
            Read(&majorNumber);
            Read(&minorNumber);
        }
    }
    return WriteDirectoryFailure(where.name.length > MAXNAMELEN ? NFS3ERR_NAMETOOLONG : NFS3ERR_NOTSUPP);
}

nfsstat3 CNFS3Prog::ProcedureREMOVE(void)
{
    return RemoveEntry(false);
}

nfsstat3 CNFS3Prog::ProcedureRMDIR(void)
{
    return RemoveEntry(true);
}

nfsstat3 CNFS3Prog::RemoveEntry(bool directory)
{
    PrintLog(directory ? "RMDIR" : "REMOVE");

    std::string dirName, fullPath;
    nfsstat3 stat = ReadDirectory(dirName, fullPath);
    if (stat != NFS3_OK) return WriteDirectoryFailure(stat);
    stat = CheckFile(dirName.c_str(), fullPath);
    const char *path = fullPath.c_str();

    wcc_data dir_wcc = {};
    dir_wcc.before.attributes_follow = GetFileAttributesForNFS(dirName.c_str(), &dir_wcc.before.attributes);

    if (stat == NFS3_OK) {
        // Both removal helpers can clear read-only attributes. Check the type first.
        const DWORD attrs = GetFileAttributesA(path);
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            stat = FileError(GetLastError());
        } else if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
            // Windows removes directory links and junctions with RemoveDirectory.
            if (!directory && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
                stat = NFS3ERR_ISDIR;
            } else {
                const DWORD error = RemoveFolder(path);
                if (error) stat = FileError(error);
            }
        } else if (directory) {
            stat = NFS3ERR_NOTDIR;
        } else {
            const DWORD error = RemoveFile(path);
            if (error) stat = FileError(error);
        }
    }

    dir_wcc.after.attributes_follow = GetFileAttributesForNFS(dirName.c_str(), &dir_wcc.after.attributes);

    Write(&stat);
    Write(&dir_wcc);

    return stat;
}

nfsstat3 CNFS3Prog::ProcedureRENAME(void)
{
    wcc_data fromdir_wcc = {}, todir_wcc = {};
    PrintLog("RENAME");
    std::string dirFromName, from, dirToName, to;
    diropargs3 source, target;
    NfsMetadata parent;
    nfsstat3 stat = ReadDirectory(dirFromName, from, source, parent);
    nfsstat3 toStatus = ReadDirectory(dirToName, to, target, parent);
    parent = {};
    if (stat == NFS3_OK) stat = toStatus;
    if (stat != NFS3_OK) {
        Write(&stat);
        Write(&fromdir_wcc);
        Write(&todir_wcc);
        return stat;
    }
    stat = CheckFile(dirFromName.c_str(), from);
    const char *pathFrom = from.c_str();
    const char *pathTo = to.c_str();

    fromdir_wcc.before.attributes_follow = GetFileAttributesForNFS((char*)dirFromName.c_str(), &fromdir_wcc.before.attributes);
    todir_wcc.before.attributes_follow = GetFileAttributesForNFS((char*)dirToName.c_str(), &todir_wcc.before.attributes);
    
    if (stat == NFS3_OK) {
        auto wait = [&](unsigned delay) {
            m_pParam->retryDelay(delay);
            // Another request could have moved either parent during the wait.
            std::string path;
            return OpenNfsAttributes(source.dir.contents.get(), path) && path == dirFromName &&
                   OpenNfsAttributes(target.dir.contents.get(), path) && path == dirToName;
        };
        DWORD error = RenameDirectory(pathFrom, pathTo, wait);
        if (error == ERROR_NOT_SUPPORTED) stat = NFS3ERR_NOTSUPP;
        else if (error != ERROR_SUCCESS) stat = FileError(error);
    }

    fromdir_wcc.after.attributes_follow = GetFileAttributesForNFS((char*)dirFromName.c_str(), &fromdir_wcc.after.attributes);
    todir_wcc.after.attributes_follow = GetFileAttributesForNFS((char*)dirToName.c_str(), &todir_wcc.after.attributes);

    Write(&stat);
    Write(&fromdir_wcc);
    Write(&todir_wcc);

    return stat;
}

nfsstat3 CNFS3Prog::ProcedureLINK(void)
{
    PrintLog("LINK");
    std::string path;
    std::string dirName, linkPath;
    post_op_attr obj_attributes = {};
    wcc_data dir_wcc = {};

    nfs_fh3 source;
    Read(&source);
    nfsstat3 stat = ReadDirectory(dirName, linkPath);
    auto pinned = OpenNfsLinkSource(source.contents.get(), path);
    if (!pinned) stat = HandleStatus(pinned);
    if (stat != NFS3_OK) {
        Write(&stat);
        Write(&obj_attributes);
        Write(&dir_wcc);
        return stat;
    }
    dir_wcc.before.attributes_follow = GetFileAttributesForNFS(dirName.c_str(), &dir_wcc.before.attributes);
    if (MakeHardLink(linkPath.c_str(), path.c_str(), NULL)) {
        pinned.file.reset();
#ifdef WINNFSD_STORAGE_TEST
        extern void NfsTestAfterHardLink(const char *);
        NfsTestAfterHardLink(path.c_str());
#endif
        // Post-op attributes are optional even when the link was created.
        obj_attributes.attributes_follow = GetFileAttributesForNFS(path.c_str(), &obj_attributes.attributes, &source);
    } else {
        stat = NewEntryError(GetLastError());
    }

    dir_wcc.after.attributes_follow = GetFileAttributesForNFS(dirName.c_str(), &dir_wcc.after.attributes);

    Write(&stat);
    Write(&obj_attributes);
    Write(&dir_wcc);

    return stat;
}

nfsstat3 CNFS3Prog::ProcedureREADDIR(void)
{
    return ReadDirectoryEntries(false);
}

nfsstat3 CNFS3Prog::ProcedureREADDIRPLUS(void)
{
    return ReadDirectoryEntries(true);
}

static cookieverf3 DirectoryVerifier(const fattr3 &attrs)
{
    const uint64 mtime = (static_cast<uint64>(attrs.mtime.seconds) << 32) | attrs.mtime.nseconds;
    const uint64 ctime = (static_cast<uint64>(attrs.ctime.seconds) << 32) | attrs.ctime.nseconds;
    constexpr uint64 multiplier = 1099511628211ULL;
    uint64 version = NfsServerEpoch();
    for (uint64 value : {attrs.fsid, attrs.fileid, mtime, ctime}) version = (version ^ value) * multiplier;
    return version;
}

static constexpr count3 kDirectoryReplyBytes = 8192;
static constexpr cookie3 kDirectoryWindowEntries = 1024;
static constexpr cookie3 kMaxPrefixEntries = 16 * kDirectoryWindowEntries;
static constexpr size_t kDirectorySearchLimit = 8;
// Allow several Linux JUKEBOX retry intervals before reclaiming an idle slot.
static constexpr ULONGLONG kDirectoryRetryGraceMs = 30000;
static constexpr size_t kDirectoryCacheBytes = 2 * 1024 * 1024;
static constexpr size_t kDirectoryWindowLimit = 64;

// Each file ID can require another round trip to a network share. Yield a
// partial page between batches instead of holding the listing lock for seconds.
static constexpr size_t kDirectoryBatch = 16;
static constexpr ULONGLONG kDirectoryMetadataMs = 250;
#ifdef WINNFSD_STORAGE_TEST
extern ULONGLONG NfsTestDirectoryTicks();
static const auto DirectoryTicks = NfsTestDirectoryTicks;
#else
static const auto DirectoryTicks = GetTickCount64;
#endif

bool CNFS3Prog::DirectoryCache::ReclaimIdleSearch()
{
    if (checkpoints.empty() || DirectoryTicks() - checkpoints.back()->savedAt < kDirectoryRetryGraceMs)
        return false;
    checkpoints.pop_back();
    return true;
}

// An exhausted search is cheap to close but its names may cost a long prefix
// scan to recover. Budget open searches separately from replayable names.
void CNFS3Prog::DirectoryCache::Trim()
{
    // Charge unfinished prefixes first. Ordinary pages can be replayed
    // without their search, but losing a prefix would undo the last retry.
    size_t searches = 0, bytes = 0, count = 0;
    for (auto it = windows.begin(); it != windows.end(); ) {
        auto &item = **it;
        if (item.search) {
            if (searches + checkpoints.size() >= kDirectorySearchLimit && !ReclaimIdleSearch())
                item.search.reset();
            else
                ++searches;
        }
        // A first window without a continuation is cheap to reconstruct.
        // Don't let a stream of short listings evict expensive late cookies.
        if (!item.search && count >= kDirectorySearchLimit && !item.start) {
            it = windows.erase(it);
            continue;
        }
        bytes += item.cacheBytes;
        if (++count + checkpoints.size() > kDirectoryWindowLimit ||
            bytes + checkpoints.size() * sizeof(DirectoryWindow) +
                (searches + checkpoints.size()) * sizeof(DirectorySearch) > kDirectoryCacheBytes) {
            windows.erase(it, windows.end());
            break;
        }
        ++it;
    }
}

std::shared_ptr<CNFS3Prog::DirectoryWindow> CNFS3Prog::DirectoryCache::Get(
    const std::string &path, fileid3 id, cookieverf3 verifier, cookie3 cookie, bool &miss, nfsstat3 &status)
{
    const cookie3 start = cookie - cookie % kDirectoryWindowEntries;
    cookie3 index = 0;
    std::unique_lock<std::mutex> lock(mutex);
    DirectoryWindow *previous = nullptr;
    if (cookie) {
        for (auto it = windows.begin(); it != windows.end(); ++it) {
            auto &item = **it;
            if (item.directory != id || item.verifier != verifier) continue;
            if (item.eof && cookie > item.start + item.names.size()) {
                status = NFS3ERR_BAD_COOKIE;
                return {};
            }
            if (item.start == start) {
                miss = false;
                windows.splice(windows.begin(), windows, it);
                return windows.front();
            }
            if (item.search && item.NextIndex() <= start &&
                (!previous || previous->NextIndex() < item.NextIndex()))
                previous = &item;
        }
    }
    miss = true;
    pending.remove_if([](const Pending &item) { return item.window.expired(); });
    for (const auto &item : pending) {
        auto page = item.window.lock();
        if (!page || page->directory != id || page->verifier != verifier ||
            page->start != start || item.restart != (cookie == 0)) continue;
        auto loaded = item.loaded;
        lock.unlock();
#ifdef WINNFSD_STORAGE_TEST
        extern void NfsTestJoinedScan();
        NfsTestJoinedScan();
#endif
        // Share names and file IDs only. Each caller applies its own reply budget,
        // reads attributes and validates the directory after assembly.
        status = loaded.get();
        return status == NFS3_OK ? page : nullptr;
    }

    // A round robin of nine cold readers must not evict each other's
    // unfinished scans forever. Reserve before unlocking, including scans
    // that have not yet published. A single batch never needs a checkpoint.
    auto saved = std::find_if(checkpoints.begin(), checkpoints.end(), [&](const auto &item) {
        return item->directory == id && item->verifier == verifier && item->start == start;
    });
    if (saved != checkpoints.end() && (!previous || previous->NextIndex() < (*saved)->resume))
        previous = saved->get();
    if (previous) index = previous->NextIndex();
    const bool reservesSearch = start - index > kDirectoryWindowEntries;
    if (reservesSearch && saved == checkpoints.end()) {
        const auto reserved = std::count_if(pending.begin(), pending.end(),
            [](const Pending &item) { return item.reservesSearch; });
        if (checkpoints.size() + reserved >= kDirectorySearchLimit && !ReclaimIdleSearch()) {
            status = NFS3ERR_JUKEBOX;
            return {};
        }
    }

    auto page = std::make_shared<DirectoryWindow>();
    page->directory = id;
    page->verifier = verifier;
    page->start = start;
    std::promise<nfsstat3> loaded;
    pending.push_back({page, loaded.get_future().share(), cookie == 0, reservesSearch});
    if (previous) {
        // Only the scanner consumes the predecessor's lookahead.
        page->search = std::move(previous->search);
    }
    if (saved != checkpoints.end()) checkpoints.erase(saved);
    lock.unlock();
    status = page->Load(path, index);
    loaded.set_value(status);
    if (status != NFS3_OK) return {};
    return page;
}

void CNFS3Prog::DirectoryCache::Publish(const std::shared_ptr<DirectoryWindow> &page, bool restart)
{
    std::lock_guard<std::mutex> lock(mutex);
    // The first validated reply publishes for all waiters. A slower reply
    // must not repeat a restart or put an evicted window back in the cache.
    auto it = std::find_if(pending.begin(), pending.end(),
        [&](const Pending &item) { return item.window.lock() == page; });
    if (it == pending.end()) return;
    pending.erase(it);
    if (page->resume) {
        page->savedAt = DirectoryTicks();
        checkpoints.push_front(page);
    } else {
        if (restart) {
            // A fresh listing keeps other readers' progress on an unchanged directory.
            checkpoints.remove_if([&](const auto &old) {
                return old->directory == page->directory && old->verifier != page->verifier;
            });
        }
        windows.remove_if([&](const auto &old) {
            return old->directory == page->directory &&
                   (restart || (old->verifier == page->verifier && old->start == page->start));
        });
        windows.push_front(page);
    }
    Trim();
}

DWORD CNFS3Prog::DirectorySearch::Start(const std::string &path)
{
#ifdef WINNFSD_STORAGE_TEST
    extern bool NfsTestLegacySearch();
    if (!NfsTestLegacySearch())
#endif
    {
        HANDLE raw = CreateFileA(path.c_str(), FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (raw != INVALID_HANDLE_VALUE) {
            directory.reset(raw);
            if (GetFileInformationByHandleEx(raw, FileIdBothDirectoryInfo, batch, sizeof(batch)))
                return ERROR_SUCCESS;
            directory.reset();
        }
    }

    // Providers without directory IDs can still enumerate names. Only switch
    // before consuming any records, never halfway through a cookie sequence.
    HANDLE first = FindFirstFileA(JoinNfsPath(path, "*").c_str(), &next);
    if (first == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND ? ERROR_NO_MORE_FILES : error;
    }
    legacy.reset(first);
    return ERROR_SUCCESS;
}

DWORD CNFS3Prog::DirectorySearch::Advance()
{
    if (legacy) return FindNextFileA(legacy.get(), &next) ? ERROR_SUCCESS : GetLastError();
    const auto *record = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(batch + offset);
    const DWORD step = record->NextEntryOffset;
    if (step) {
        if (step % 8 || step < offsetof(FILE_ID_BOTH_DIR_INFO, FileName) ||
            step > sizeof(batch) - offset - offsetof(FILE_ID_BOTH_DIR_INFO, FileName))
            return ERROR_INVALID_DATA;
        offset += step;
        return ERROR_SUCCESS;
    }
    offset = 0;
    return GetFileInformationByHandleEx(directory.get(), FileIdBothDirectoryInfo, batch, sizeof(batch))
        ? ERROR_SUCCESS : GetLastError();
}

bool CNFS3Prog::DirectorySearch::Current(DirectoryName &item) const
{
    if (legacy) {
        item.name = next.cFileName;
        return true;
    }
    const auto *record = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(batch + offset);
    const size_t bytes = record->FileNameLength;
    if (!bytes || bytes % sizeof(WCHAR) ||
        bytes > sizeof(batch) - offset - offsetof(FILE_ID_BOTH_DIR_INFO, FileName)) return false;
    char name[MAX_PATH];
    const int length = WideCharToMultiByte(AreFileApisANSI() ? CP_ACP : CP_OEMCP, 0,
        record->FileName, static_cast<int>(bytes / sizeof(WCHAR)), name, sizeof(name) - 1, nullptr, nullptr);
    if (!length) return false;
    item.name.assign(name, length);
    // Special entries and unsupported IDs retain the existing handle-based semantics.
    if (!(record->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && record->FileId.QuadPart != -1)
        item.id = static_cast<fileid3>(record->FileId.QuadPart);
    return true;
}

nfsstat3 CNFS3Prog::DirectoryWindow::Load(const std::string &path, cookie3 index)
{
#ifdef WINNFSD_STORAGE_TEST
    extern void NfsTestDirectoryScan();
#endif
    const cookie3 firstIndex = index;
    const auto scanStart = index < start ? DirectoryTicks() : 0;
    if (!search) {
        // Restart, random cookie or evicted predecessor: reconstruct the position.
        search.reset(new DirectorySearch);
        const DWORD result = search->Start(path);
        if (result == ERROR_NO_MORE_FILES) search.reset();
        else if (result != ERROR_SUCCESS) return NFS3ERR_IO;
    }
    while (search && names.size() < kDirectoryWindowEntries) {
#ifdef WINNFSD_STORAGE_TEST
        NfsTestDirectoryScan();
#endif
        if (index >= start) {
            names.emplace_back();
            if (!search->Current(names.back())) return NFS3ERR_IO;
        }
        ++index;
        const DWORD result = search->Advance();
        if (result != ERROR_SUCCESS) {
            if (result != ERROR_NO_MORE_FILES) return NFS3ERR_IO;
            search.reset();
        } else if (index < start && (index - firstIndex) % kDirectoryWindowEntries == 0 &&
                   (index - firstIndex >= kMaxPrefixEntries ||
                    DirectoryTicks() - scanStart >= kDirectoryMetadataMs)) {
            // Keep the search and lookahead. No entries are exposed until the
            // requested window is reached and its verifier has been rechecked.
            resume = index;
            eof = false;
            return NFS3_OK;
        }
    }
    eof = !search;
    cacheBytes = sizeof(*this) + names.capacity() * sizeof(DirectoryName);
    for (const auto &item : names) cacheBytes += item.name.capacity() + 1;
    return index < start ? NFS3ERR_BAD_COOKIE : NFS3_OK;
}

nfsstat3 CNFS3Prog::ReadDirectoryEntries(bool plus)
{
    PrintLog(plus ? "READDIRPLUS" : "READDIR");
    std::string path;
    nfs_fh3 directory;
    Read(&directory);
    cookie3 cookie;
    cookieverf3 requestedVerifier;
    count3 count, maxcount = 0;
    Read(&cookie);
    Read(&requestedVerifier);
    Read(&count);
    if (plus) Read(&maxcount);

    post_op_attr dir_attributes = {};
    auto failure = [&](nfsstat3 status) {
        Write(&status);
        Write(&dir_attributes);
        return status;
    };
    nfsstat3 status = NFS3_OK;
    {
        auto opened = OpenNfsAttributes(directory.contents.get(), path);
        if (!opened) return failure(HandleStatus(opened));
        PrintLog(" %s ", path.c_str());
        if (IsUncPath(path)) {
            // SMB can retain pre-mutation timestamps on the first handle.
            // Reopen before deriving the verifier, even for cookie zero.
            opened.file.reset();
            if (!GetFileAttributesForNFS(path.c_str(), &dir_attributes.attributes, &directory, &status))
                return failure(status);
        } else {
            FillOpenAttributes(opened, dir_attributes.attributes);
        }
    }
    dir_attributes.attributes_follow = true;
    if (dir_attributes.attributes.type != NF3DIR) return failure(NFS3ERR_NOTDIR);

    cookieverf3 verifier = DirectoryVerifier(dir_attributes.attributes);
    if (cookie != 0 && verifier != requestedVerifier) return failure(NFS3ERR_BAD_COOKIE);

    // Both replies have a directory attributes flag, verifier, end-of-list and eof.
    constexpr count3 fattrBytes = 84;
    constexpr count3 fixedBytes = 4 + 8 + 4 + 4;
    // Bound per-request work and datagram size even for very large client budgets.
    count3 remaining = (std::min)(plus ? maxcount : count, kDirectoryReplyBytes);
    if (remaining < fixedBytes) return failure(NFS3ERR_TOOSMALL);
    remaining -= fixedBytes;
    count3 directoryBytes = count;

    struct Entry {
        fileid3 fileid;
        filename3 name;
        cookie3 cookie;
        post_op_attr attributes = {};
        post_op_fh3 object;
    };
    // Entry owns opaque buffers. Grow in place without copying existing entries.
    std::deque<Entry> entries;
    const fileid3 id = dir_attributes.attributes.fileid;
    const bool restart = cookie == 0;
    bool miss;
    const auto page = m_cache.Get(path, id, verifier, cookie, miss, status);
    if (!page) return failure(status);
    auto validate = [&]() -> nfsstat3 {
        dir_attributes.attributes_follow = GetFileAttributesForNFS(path.c_str(), &dir_attributes.attributes, &directory, &status);
        if (!dir_attributes.attributes_follow) return status;
        return DirectoryVerifier(dir_attributes.attributes) == verifier ? NFS3_OK : NFS3ERR_BAD_COOKIE;
    };
    if (page->resume) {
        const auto result = validate();
        if (result != NFS3_OK) return failure(result);
        m_cache.Publish(page, false);
        return failure(NFS3ERR_JUKEBOX);
    }
    const auto &window = *page;
    auto index = static_cast<size_t>(cookie - window.start);
    if (index > window.names.size()) return failure(NFS3ERR_BAD_COOKIE);

    auto encodedEntrySize = [](const std::string &name) {
        const auto length = static_cast<count3>(name.size());
        return 4 + 8 + 4 + ((length + 3) & ~3u) + 8; // presence, fileid, name, cookie
    };
    const count3 plusFlags = plus ? 8 : 0;
    const count3 firstEntryBytes = index < window.names.size()
        ? encodedEntrySize(window.names[index].name) + plusFlags : 0;
    // Leave room for progress before reserving space for optional directory attributes.
    const bool includeDirectoryAttributes = remaining >= fattrBytes + firstEntryBytes;
    if (includeDirectoryAttributes) remaining -= fattrBytes;
    const auto metadataStart = DirectoryTicks();
    while (index < window.names.size()) {
        if (!entries.empty() && entries.size() % kDirectoryBatch == 0 &&
            DirectoryTicks() - metadataStart >= kDirectoryMetadataMs) break;
        const auto &item = window.names[index];
        const auto &name = item.name;
        const count3 entryBytes = encodedEntrySize(name);
        const count3 required = entryBytes + plusFlags;
        if (required > remaining || (plus && entryBytes > directoryBytes)) break;
        remaining -= required;
        if (plus) directoryBytes -= entryBytes;

        entries.emplace_back();
        auto &entry = entries.back();
        entry.name.Set(name.c_str());
        entry.cookie = ++cookie;
        entry.object.handle_follows = false;
        // Extended Win32 paths do not interpret dot components. Never cache
        // synthetic paths or return a parent handle outside the export.
        if (name == "." || name == "..") {
            entry.fileid = name == "." ? id : ParentDirectoryID(path, id);
            ++index;
            continue;
        }
        constexpr count3 handleBytes = 4 + NFS3_FHSIZE;
        const bool includeHandle = plus && remaining >= handleBytes;
        if (!includeHandle && item.id) {
#ifdef WINNFSD_STORAGE_TEST
            extern void NfsTestBatchedId();
            NfsTestBatchedId();
#endif
            entry.fileid = item.id;
            ++index;
            continue;
        }
        const std::string child = JoinNfsPath(path, name);
        if (includeHandle) {
            auto file = LookupNfsAttributes(child.c_str(), entry.object.handle.contents.get());
            if (file) {
                entry.fileid = GetFileID(file.info);
                entry.object.handle_follows = true;
                remaining -= handleBytes;
                if (remaining >= fattrBytes) {
                    FillOpenAttributes(file, entry.attributes.attributes);
                    entry.attributes.attributes_follow = true;
                    remaining -= fattrBytes;
                }
            }
        }
        if (!entry.object.handle_follows) entry.fileid = GetFileID(child.c_str());

        ++index;
    }
    bool eof = index == window.names.size() && window.eof;
    if (!eof && entries.empty()) return failure(NFS3ERR_TOOSMALL);

    // Windows writers can change a directory while a page is being assembled.
    status = validate();
    if (status != NFS3_OK) return failure(status);

    if (miss) m_cache.Publish(page, restart);

    dir_attributes.attributes_follow = includeDirectoryAttributes;
    Write(&status);
    Write(&dir_attributes);
    Write(&verifier);
    bool follows = true;
    for (auto &entry : entries) {
        Write(&follows);
        Write(&entry.fileid);
        Write(&entry.name);
        Write(&entry.cookie);
        if (plus) {
            Write(&entry.attributes);
            Write(&entry.object);
        }
    }
    follows = false;
    Write(&follows);
    Write(&eof);
    return status;
}

#ifdef WINNFSD_STORAGE_TEST
extern BOOL NfsTestDiskSpace(const char *, ULARGE_INTEGER *, ULARGE_INTEGER *, ULARGE_INTEGER *);
static const auto QueryDiskSpace = NfsTestDiskSpace;
#else
static const auto QueryDiskSpace = GetDiskFreeSpaceExA;
#endif

nfsstat3 CNFS3Prog::ProcedureFSSTAT(void)
{
    PrintLog("FSSTAT");
    nfs_fh3 object;
    Read(&object);
    std::string path;
    auto entry = OpenNfsAttributes(object.contents.get(), path);
    post_op_attr obj_attributes = {};
    ULARGE_INTEGER available = {}, total = {}, freeBytes = {};
    nfsstat3 stat = HandleStatus(entry);
    if (entry) {
        FillOpenAttributes(entry, obj_attributes.attributes);
        obj_attributes.attributes_follow = true;
        // FSSTAT accepts any object. Windows needs a directory, with a trailing slash for UNC.
        if (obj_attributes.attributes.type != NF3DIR) path.resize(PathSeparator(path) + 1);
        if (!path.empty() && !EndsInPathSeparator(path)) path += '\\';
        stat = !path.empty() && QueryDiskSpace(path.c_str(), &available, &total, &freeBytes)
            ? NFS3_OK : NFS3ERR_IO;
    }

    Write(&stat);
    Write(&obj_attributes);

    if (stat == NFS3_OK) {
        Write(&total.QuadPart);
        Write(&freeBytes.QuadPart);
        Write(&available.QuadPart);
        size3 files = 0;
        uint32 invarsec = 0;
        Write(&files); // tfiles
        Write(&files); // ffiles
        Write(&files); // afiles
        Write(&invarsec);
    }

    return stat;
}

nfsstat3 CNFS3Prog::ProcedureFSINFO(void)
{
    PrintLog("FSINFO");
    nfs_fh3 object;
    post_op_attr obj_attributes = {};
    Read(&object);
    nfsstat3 stat = RequestAttributes(object, obj_attributes.attributes);
    obj_attributes.attributes_follow = stat == NFS3_OK;

    Write(&stat);
    Write(&obj_attributes);

    if (stat == NFS3_OK) {
        uint32 maxTransfer = TransferLimit(*m_pParam), preferred = kPreferredTransfer, multiple = 4096;
        uint32 dtpref = kDirectoryReplyBytes;
        size3 maxfilesize = 0x7FFFFFFFFFFFFFFF;
        nfstime3 time_delta = {1, 0};
        uint32 properties = FSF3_LINK | FSF3_SYMLINK | FSF3_CANSETTIME;
        Write(&maxTransfer);
        Write(&preferred);
        Write(&multiple);
        Write(&maxTransfer);
        Write(&preferred);
        Write(&multiple);
        Write(&dtpref);
        Write(&maxfilesize);
        Write(&time_delta);
        Write(&properties);
    }

    return stat;
}

nfsstat3 CNFS3Prog::ProcedurePATHCONF(void)
{
    PrintLog("PATHCONF");
    nfs_fh3 object;
    post_op_attr obj_attributes = {};
    Read(&object);
    nfsstat3 stat = RequestAttributes(object, obj_attributes.attributes);
    obj_attributes.attributes_follow = stat == NFS3_OK;

    Write(&stat);
    Write(&obj_attributes);

    if (stat == NFS3_OK) {
        uint32 linkmax = 1023, name_max = MAXNAMELEN;
        bool no_trunc = true, chown_restricted = true, case_insensitive = true, case_preserving = true;
        Write(&linkmax);
        Write(&name_max);
        Write(&no_trunc);
        Write(&chown_restricted);
        Write(&case_insensitive);
        Write(&case_preserving);
    }

    return stat;
}

nfsstat3 CNFS3Prog::ProcedureCOMMIT(void)
{
    PrintLog("COMMIT");
    std::string path;
    nfs_fh3 requestHandle;
    nfsstat3 stat = GetPath(path, requestHandle);
    offset3 offset;
    count3 count;
    Read(&offset);
    Read(&count);

    // Every successful WRITE is FILE_SYNC. No range has pending volatile data.
    wcc_data file_wcc = {};
    if (stat == NFS3_OK) {
#ifdef WINNFSD_RACE_TEST
        NfsTestBeforeFileOpen(path.c_str(), NFSPROC3_COMMIT);
#endif
        auto &attrs = file_wcc.after.attributes;
        if (GetFileAttributesForNFS(path.c_str(), &attrs, &requestHandle, &stat)) {
            file_wcc.after.attributes_follow = true;
            file_wcc.before = {true, {attrs.size, attrs.mtime, attrs.ctime}};
        }
    }
    Write(&stat);
    Write(&file_wcc);
    if (stat == NFS3_OK) {
        writeverf3 verf = NfsServerEpoch();
        Write(&verf);
    }
    return stat;
}

nfsstat3 CNFS3Prog::ProcedureNOIMP(void)
{
    PrintLog("NOIMP");
    m_nResult = PRC_NOTIMP;

    return NFS3_OK;
}

void CNFS3Prog::Read(bool *pBool)
{
    uint32 b;

    if (m_pInStream->Read(&b) < sizeof(uint32) || b > 1) {
        throw __LINE__;
    }
        
    *pBool = b == 1;
}

void CNFS3Prog::Read(uint32 *pUint32)
{
    if (m_pInStream->Read(pUint32) < sizeof(uint32)) {
        throw __LINE__;
    }       
}

void CNFS3Prog::Read(uint64 *pUint64)
{
    if (m_pInStream->Read8(pUint64) < sizeof(uint64)) {
        throw __LINE__;
    }        
}

void CNFS3Prog::Read(sattr3 *pAttr)
{
    Read(&pAttr->mode.set_it);

    if (pAttr->mode.set_it) {
        Read(&pAttr->mode.mode);
    }
        
    Read(&pAttr->uid.set_it);

    if (pAttr->uid.set_it) {
        Read(&pAttr->uid.uid);
    }  

    Read(&pAttr->gid.set_it);

    if (pAttr->gid.set_it) {
        Read(&pAttr->gid.gid);
    }       

    Read(&pAttr->size.set_it);

    if (pAttr->size.set_it) {
        Read(&pAttr->size.size);
    }       

    Read(&pAttr->atime.set_it);

    if (pAttr->atime.set_it == SET_TO_CLIENT_TIME) {
        Read(&pAttr->atime.atime);
    }
        
    Read(&pAttr->mtime.set_it);

    if (pAttr->mtime.set_it == SET_TO_CLIENT_TIME) {
        Read(&pAttr->mtime.mtime);
    }        
}

void CNFS3Prog::Read(sattrguard3 *pGuard)
{
    Read(&pGuard->check);

    if (pGuard->check) {
        Read(&pGuard->obj_ctime);
    }        
}

void CNFS3Prog::Read(diropargs3 *pDir)
{
    Read(&pDir->dir);
    Read(&pDir->name);
}

void CNFS3Prog::Read(opaque *pOpaque)
{
    if (!pOpaque) throw __LINE__;
    uint32 len, byte;

    Read(&len);
    unsigned int padding = (4 - (len & 3)) & 3;
    unsigned int remaining = m_pInStream->GetSize();
    if (len > remaining || padding > remaining - len ||
        (dynamic_cast<nfs_fh3 *>(pOpaque) && len != NFS3_FHSIZE)) throw __LINE__;
    // A complete XDR string can exceed the filesystem limit. Consume it
    // without allocating it, then decode the rest of the procedure normally.
    if ((dynamic_cast<filename3 *>(pOpaque) && len > MAXNAMELEN) ||
        (dynamic_cast<nfspath3 *>(pOpaque) && len > MAXPATHLEN)) {
        if (m_pInStream->Skip(len + padding) != len + padding) throw __LINE__;
        pOpaque->length = len;
        return;
    }
    // A file handle is already allocated at its fixed wire length.
    if (!dynamic_cast<nfs_fh3 *>(pOpaque)) pOpaque->SetSize(len);

    if (m_pInStream->Read(pOpaque->contents.get(), len) < len) {
        throw __LINE__;
    }        
    if (dynamic_cast<nfs_fh3 *>(pOpaque)) {
        for (unsigned int i = sizeof(unsigned int); i < len; ++i)
            if ((i < NFS_GENERATION_OFFSET || i >= NFS_EPOCH_OFFSET + sizeof(uint64_t)) &&
                pOpaque->contents[i] != 0) throw __LINE__;
    }

    len = 4 - (len & 3);

    if (len != 4) {
        if (m_pInStream->Read(&byte, len) < len) {
            throw __LINE__;
        }            
    }
}

void CNFS3Prog::Read(nfstime3 *pTime)
{
    Read(&pTime->seconds);
    Read(&pTime->nseconds);
}

void CNFS3Prog::Read(createhow3 *pHow)
{
    Read(&pHow->mode);

    if (pHow->mode == UNCHECKED || pHow->mode == GUARDED) {
        Read(&pHow->obj_attributes);
    } else if (pHow->mode == EXCLUSIVE) {
        Read(&pHow->verf);
    }       
}

void CNFS3Prog::Read(symlinkdata3 *pSymlink)
{
	Read(&pSymlink->symlink_attributes);
	Read(&pSymlink->symlink_data);
}

void CNFS3Prog::Write(bool *pBool)
{
    m_pOutStream->Write(*pBool ? 1 : 0);
}

void CNFS3Prog::Write(uint32 *pUint32)
{
    m_pOutStream->Write(*pUint32);
}

void CNFS3Prog::Write(uint64 *pUint64)
{
    m_pOutStream->Write8(*pUint64);
}

void CNFS3Prog::Write(fattr3 *pAttr)
{
    Write(&pAttr->type);
    Write(&pAttr->mode);
    Write(&pAttr->nlink);
    Write(&pAttr->uid);
    Write(&pAttr->gid);
    Write(&pAttr->size);
    Write(&pAttr->used);
    Write(&pAttr->rdev);
    Write(&pAttr->fsid);
    Write(&pAttr->fileid);
    Write(&pAttr->atime);
    Write(&pAttr->mtime);
    Write(&pAttr->ctime);
}

void CNFS3Prog::Write(opaque *pOpaque)
{
    uint32 len, byte;

    Write(&pOpaque->length);
    m_pOutStream->Write(pOpaque->contents.get(), pOpaque->length);
    len = pOpaque->length & 3;

    if (len != 0) {
        byte = 0;
        m_pOutStream->Write(&byte, 4 - len);
    }
}

void CNFS3Prog::Write(wcc_data *pWcc)
{
    Write(&pWcc->before);
    Write(&pWcc->after);
}

void CNFS3Prog::Write(post_op_attr *pAttr)
{
    Write(&pAttr->attributes_follow);

    if (pAttr->attributes_follow) {
        Write(&pAttr->attributes);
    }      
}

void CNFS3Prog::Write(pre_op_attr *pAttr)
{
    Write(&pAttr->attributes_follow);

    if (pAttr->attributes_follow) {
        Write(&pAttr->attributes);
    }    
}

void CNFS3Prog::Write(post_op_fh3 *pObj)
{
    Write(&pObj->handle_follows);

    if (pObj->handle_follows) {
        Write(&pObj->handle);
    }     
}

void CNFS3Prog::Write(nfstime3 *pTime)
{
    Write(&pTime->seconds);
    Write(&pTime->nseconds);
}

void CNFS3Prog::Write(specdata3 *pSpec)
{
    Write(&pSpec->specdata1);
    Write(&pSpec->specdata2);
}

void CNFS3Prog::Write(wcc_attr *pAttr)
{
    Write(&pAttr->size);
    Write(&pAttr->mtime);
    Write(&pAttr->ctime);
}

nfsstat3 CNFS3Prog::GetPath(std::string &path, nfs_fh3 &object)
{
    Read(&object);
    const auto status = HandleStatus(OpenNfsAttributes(object.contents.get(), path));
    if (status == NFS3_OK) PrintLog(" %s ", path.c_str());
    else path.clear();
    return status;
}

nfsstat3 CNFS3Prog::ReadDirectory(std::string &dirName, std::string &fullPath)
{
    diropargs3 request;
    NfsMetadata directory;
    return ReadDirectory(dirName, fullPath, request, directory);
}

nfsstat3 CNFS3Prog::ReadParent(std::string &dirName, std::string &fullPath,
                               diropargs3 &request, NfsMetadata &directory)
{
    Read(&request);
    if (request.name.length > MAXNAMELEN) return NFS3ERR_NAMETOOLONG;
    std::string name(request.name.name, request.name.length);
    if (!ValidNfsComponent(name, GetACP())) throw __LINE__;

    directory = OpenNfsAttributes(request.dir.contents.get(), dirName);
    if (!directory) return HandleStatus(directory);
    // A validated directory junction can be traversed even though GETATTR
    // reports the reparse point itself as NF3LNK.
    if (!(directory.info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return NFS3ERR_NOTDIR;
    // An unmatched shell glob reaches NFS as a literal name. After validating
    // the parent, report absence without ever passing a pattern to Win32.
    if ((m_pParam->nProc == NFSPROC3_LOOKUP || m_pParam->nProc == NFSPROC3_REMOVE) &&
        name.find_first_of("*?") != std::string::npos) return NFS3ERR_NOENT;
    fullPath = JoinNfsPath(dirName, name);
    return NFS3_OK;
}

nfsstat3 CNFS3Prog::ReadDirectory(std::string &dirName, std::string &fullPath,
                                  diropargs3 &request, NfsMetadata &directory)
{
    nfsstat3 stat = ReadParent(dirName, fullPath, request, directory);
    if (stat != NFS3_OK) return stat;
    if (!IsNfsPathAllowed(fullPath.c_str(), true)) return NFS3ERR_ACCES;
    PrintLog(" %s ", fullPath.c_str());
    return NFS3_OK;
}

// CREATE, MKDIR, SYMLINK, MKNOD, REMOVE and RMDIR share the same failure reply.
nfsstat3 CNFS3Prog::WriteDirectoryFailure(nfsstat3 status)
{
    wcc_data missing = {};
    Write(&status);
    Write(&missing);
    return status;
}

nfsstat3 CNFS3Prog::CheckFile(const char *directory, std::string &fullPath)
{
    // FileExists will not work for the root of a drive, e.g. \\?\D:\, therefore check if it is a drive root with GetDriveType
    if (directory == NULL || (!FileExists(directory) && GetDriveType(directory) < 2) || fullPath.empty()) {
        return NFS3ERR_STALE;
    }
        
    if (!ResolveFileName(fullPath)) {
        return NFS3ERR_NOENT;
    }
        
    return NFS3_OK;
}

bool CNFS3Prog::GetFileHandle(const char *path, nfs_fh3 *pObject, FileIdentityCheck *check)
{
	unsigned char *handle = path && pObject && IsNfsPathAllowed(path) ? ::GetFileHandle(path, check) : NULL;
	if (!handle) {
		PrintLog("no filehandle(path %s)", path);
		return false;
	}
    auto err = memcpy_s(pObject->contents.get(), NFS3_FHSIZE, handle, pObject->length);
	if (err != 0) {
		PrintLog(" err %d ", err);
		return false;
	}

    return true;
}

static nfstime3 FileTimeToNfsTime(ULONGLONG ticks)
{
    if (ticks < kUnixEpoch) return {};
    ticks -= kUnixEpoch;
    if (ticks / kFileTimeTicksPerSecond > MAXDWORD) return {MAXDWORD, 999999999};
    return {static_cast<uint32>(ticks / kFileTimeTicksPerSecond),
            static_cast<uint32>((ticks % kFileTimeTicksPerSecond) * 100)};
}

static nfstime3 FileTimeToNfsTime(const FILETIME &time)
{
    return FileTimeToNfsTime((static_cast<ULONGLONG>(time.dwHighDateTime) << 32) | time.dwLowDateTime);
}

static void FillWcc(HANDLE file, BY_HANDLE_FILE_INFORMATION &info, wcc_attr &attrs)
{
    LONGLONG changeTime = 0;
    // A writer may have resized the file during path validation. Retry once
    // on the same handle, keeping size and mtime from a single snapshot.
    for (int attempt = 0; attempt < 2; ++attempt) {
        FILE_BASIC_INFO basic;
        if (!GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic))) break;
        if (basic.LastWriteTime.LowPart == info.ftLastWriteTime.dwLowDateTime &&
            static_cast<DWORD>(basic.LastWriteTime.HighPart) == info.ftLastWriteTime.dwHighDateTime) {
            changeTime = basic.ChangeTime.QuadPart;
            break;
        }
        BY_HANDLE_FILE_INFORMATION refreshed;
        if (attempt || !GetFileInformationByHandle(file, &refreshed)) break;
        info = refreshed;
    }
    attrs.size = (static_cast<ULONGLONG>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    attrs.mtime = FileTimeToNfsTime(info.ftLastWriteTime);
    // Do not mix in a change time from a newer write.
    attrs.ctime = changeTime > 0 ? FileTimeToNfsTime(static_cast<ULONGLONG>(changeTime)) : attrs.mtime;
}

static bool QueryFileAttributes(HANDLE file, BY_HANDLE_FILE_INFORMATION &info, wcc_attr &attrs)
{
    if (!GetFileInformationByHandle(file, &info)) return false;
    FillWcc(file, info, attrs);
    return true;
}

static nfsstat3 ReadFileAttributes(const char *path, const nfs_fh3 *expected,
                                  BY_HANDLE_FILE_INFORMATION &info, wcc_attr &attrs)
{
    if (!path) return NFS3ERR_STALE;
    HANDLE file = CreateFileA(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return expected ? HandleOpenError(error) : FileError(error);
    }
    NfsFile opened(file);
    if (expected) {
        const auto status = CheckOpenFile(*expected, file);
        if (status != NFS3_OK) return status;
    }
    return QueryFileAttributes(file, info, attrs) ? NFS3_OK : NFS3ERR_IO;
}

bool CNFS3Prog::GetFileAttributesForNFS(const char *path, wcc_attr *pAttr, const nfs_fh3 *expected)
{
    BY_HANDLE_FILE_INFORMATION info;
    return ReadFileAttributes(path, expected, info, *pAttr) == NFS3_OK;
}

bool CNFS3Prog::GetFileAttributesForNFS(const char *path, fattr3 *pAttr, const nfs_fh3 *expected, nfsstat3 *status)
{
    BY_HANDLE_FILE_INFORMATION info;
    wcc_attr attrs;
    const nfsstat3 result = ReadFileAttributes(path, expected, info, attrs);
    if (status) *status = result;
    if (result != NFS3_OK) return false;
    FillAttributes(pAttr, info, attrs);
    return true;
}

nfsstat3 CNFS3Prog::RequestAttributes(const nfs_fh3 &object, fattr3 &attrs)
{
    std::string path;
    auto file = OpenNfsAttributes(object.contents.get(), path);
    if (!file) return HandleStatus(file);
    PrintLog(" %s ", path.c_str());
    FillOpenAttributes(file, attrs);
    return NFS3_OK;
}

void CNFS3Prog::FillOpenAttributes(NfsMetadata &entry, fattr3 &attrs)
{
#ifdef WINNFSD_STORAGE_TEST
    extern void NfsTestBeforeAttributes();
    if (!(entry.info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) NfsTestBeforeAttributes();
#endif
    wcc_attr wcc;
    FillWcc(entry.file.get(), entry.info, wcc);
    FillAttributes(&attrs, entry.info, wcc);
}

void CNFS3Prog::FillAttributes(fattr3 *pAttr, const BY_HANDLE_FILE_INFORMATION &info, const wcc_attr &attrs)
{
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) pAttr->type = NF3LNK;
    else if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) pAttr->type = NF3DIR;
    else pAttr->type = NF3REG; // ARCHIVE and NORMAL are optional on regular files.

    pAttr->mode = 0;

	// Set execution right for all
    pAttr->mode |= 0x49;

    // Set read right for all
    pAttr->mode |= 0x124;

    //if ((info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) == 0) {
        pAttr->mode |= 0x92;
    //}

    pAttr->nlink = info.nNumberOfLinks;
    pAttr->uid = m_nUID;
    pAttr->gid = m_nGID;
    pAttr->size = attrs.size;
    pAttr->used = pAttr->size;
    pAttr->rdev.specdata1 = 0;
    pAttr->rdev.specdata2 = 0;
    pAttr->fsid = info.dwVolumeSerialNumber;
    pAttr->fileid = GetFileID(info);
    pAttr->atime = FileTimeToNfsTime(info.ftLastAccessTime);
    pAttr->mtime = attrs.mtime;
    pAttr->ctime = attrs.ctime;
}
