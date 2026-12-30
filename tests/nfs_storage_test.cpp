// In-process NFSv3 requests, with a second process for restart/replay tests.
// Run via tests\run_race_tests.cmd. No listeners or installed server required.
#include "../src/NFS3Prog.h"
#include "../src/FileTable.h"
#include "../src/SocketStream.h"
#include "../src/conv.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <process.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <winioctl.h>
#ifdef WINNFSD_RPC_TEST
#include "../src/RPCServer.h"
#include "../src/NFSProg.h"
#include "../src/PortmapProg.h"
#endif

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "storage test line %d failed: %s (Windows %lu)\n", __LINE__, #expr, GetLastError()); \
    exit(1); } } while (0)

using Bytes = std::vector<unsigned char>;
static CNFS3Prog program;
static std::string root;
static Bytes directory;
#ifdef WINNFSD_PROFILE
static thread_local unsigned flushes;
#else
static unsigned flushes;
#endif
static thread_local unsigned directoryScans;
static thread_local bool legacySearch;
static thread_local unsigned batchedIds;
bool NfsTestLegacySearch() { return legacySearch; }
void NfsTestBatchedId() { ++batchedIds; }
static thread_local std::function<void()> beforeScan;
static thread_local HANDLE joinedScan;
void NfsTestJoinedScan()
{
    if (joinedScan) SetEvent(joinedScan);
}
static bool slowDirectory;
static ULONGLONG directoryTicks;
ULONGLONG NfsTestDirectoryTicks()
{
    if (!slowDirectory) return GetTickCount64();
    return directoryTicks += 300;
}

static thread_local DWORD deniedAccess;
static thread_local unsigned accessOpens;
bool NfsTestDenyAccess(DWORD rights)
{
    ++accessOpens;
    return (rights & deniedAccess) != 0;
}

static thread_local unsigned pathResolutions;
static thread_local unsigned failResolution;

DWORD NfsTestResolveOpenPath()
{
    ++pathResolutions;
    if (failResolution && --failResolution == 0) return ERROR_BAD_NET_RESP;
    return ERROR_SUCCESS;
}

enum Fault { None, ShortWrite, FullDisk, FlushError, ShortWriteFlushError, StopBeforeWrite, StopBeforePublish, CompetingCreate, FailCreateLookup, FailSetTime, OpenHostWriter };
static Fault fault;

enum class ReparseFault { None, Failed, Short };
static ReparseFault reparseFault;

BOOL NfsTestReadReparse(HANDLE file, void *buffer, DWORD size, DWORD *bytes)
{
    if (reparseFault == ReparseFault::Failed) {
        SetLastError(ERROR_READ_FAULT);
        return FALSE;
    }
    if (reparseFault == ReparseFault::Short) {
        *bytes = 4;
        return TRUE;
    }
    return DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0, buffer, size, bytes, NULL);
}

static bool diskSpaceFailure;

BOOL NfsTestDiskSpace(const char *path, ULARGE_INTEGER *available, ULARGE_INTEGER *total, ULARGE_INTEGER *freeBytes)
{
    CHECK(EndsInPathSeparator(path));
    const DWORD attrs = GetFileAttributesA(path);
    CHECK(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY));
    if (diskSpaceFailure) return FALSE;
    available->QuadPart = 0x100000001ULL;
    total->QuadPart = 0x400000004ULL;
    freeBytes->QuadPart = 0x200000002ULL;
    return TRUE;
}

enum class MoveFault { None, DenyOnce, ReplaceTarget, ChangeCreationTime };
static MoveFault moveFault;

BOOL NfsTestMoveFileEx(const char *from, const char *to, DWORD flags)
{
    if (moveFault == MoveFault::None) return MoveFileExA(from, to, flags);
    if (moveFault == MoveFault::ChangeCreationTime) {
        moveFault = MoveFault::None;
        if (!MoveFileExA(from, to, flags)) return FALSE;
        HANDLE file = CreateFileA(to, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  NULL, OPEN_EXISTING, 0, NULL);
        const FILETIME creation = {12345678, 31000000};
        CHECK(file != INVALID_HANDLE_VALUE && SetFileTime(file, &creation, NULL, NULL) && CloseHandle(file));
        return TRUE;
    }
    if (moveFault == MoveFault::ReplaceTarget) {
        CHECK(MoveFileA(to, (root + "\\saved").c_str()));
        CHECK(CopyFileA((root + "\\saved").c_str(), to, TRUE));
    }
    moveFault = MoveFault::None;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

bool NfsTestFailCreateLookup()
{
    return fault == FailCreateLookup;
}

static thread_local std::function<void()> beforeSetTime;
bool NfsTestFailSetTime()
{
    if (beforeSetTime) beforeSetTime();
    if (fault != FailSetTime) return false;
    fault = None;
    return true;
}

static std::string renameOnScan;

void NfsTestDirectoryScan()
{
    if (beforeScan) beforeScan();
    ++directoryScans;
    if (!renameOnScan.empty() && directoryScans == 2) {
        // The first name is already buffered. Change the directory outside NFS.
        CHECK(MoveFileA((renameOnScan + "\\old").c_str(), (renameOnScan + "\\new").c_str()));
        renameOnScan.clear();
    }
}

// Only the delayed writer waits, after seeking on its own handle.
static thread_local std::function<void()> beforeWrite;

BOOL NfsTestWrite(HANDLE file, const void *data, DWORD size, DWORD *written, LPOVERLAPPED)
{
    if (fault == StopBeforeWrite) _exit(80);
    if (fault == FullDisk) { SetLastError(ERROR_DISK_FULL); return FALSE; }
    if (fault == OpenHostWriter) {
        // The NFS writer already holds its handle. Open a second writer in
        // the opposite order and write beyond the pending NFS range.
        HANDLE host = CreateFileA((root + "\\shared").c_str(), GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        CHECK(host != INVALID_HANDLE_VALUE);
        DWORD n = 0;
        CHECK(SetFilePointer(host, 8, NULL, FILE_BEGIN) == 8);
        CHECK(WriteFile(host, "TAIL", 4, &n, NULL) && n == 4);
        CHECK(CloseHandle(host));
    }
    if (beforeWrite) beforeWrite();
    const bool shortWrite = fault == ShortWrite || fault == ShortWriteFlushError;
    return WriteFile(file, data, shortWrite ? size - 1 : size, written, NULL);
}

BOOL NfsTestFlush(HANDLE file)
{
    ++flushes;
    if (fault == FlushError || fault == ShortWriteFlushError) { SetLastError(ERROR_WRITE_FAULT); return FALSE; }
    if (!FlushFileBuffers(file)) return FALSE;
    if (flushes == 2 && fault == StopBeforePublish) _exit(81);
    if (flushes == 2 && fault == CompetingCreate) {
        HANDLE winner = CreateFileA((root + "\\race").c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                    NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        CHECK(winner != INVALID_HANDLE_VALUE);
        DWORD written = 0;
        CHECK(WriteFile(winner, "KEEP", 4, &written, NULL) && written == 4);
        CHECK(CloseHandle(winner));
    }
    return TRUE;
}

static void word(Bytes &b, unsigned n)
{
    for (int shift = 24; shift >= 0; shift -= 8) b.push_back((unsigned char)(n >> shift));
}

static void word64(Bytes &b, uint64_t value)
{
    word(b, static_cast<unsigned>(value >> 32));
    word(b, static_cast<unsigned>(value));
}

static unsigned get(const Bytes &b, size_t i)
{
    CHECK(i + 4 <= b.size());
    return (unsigned(b[i]) << 24) | (b[i+1] << 16) | (b[i+2] << 8) | b[i+3];
}

static uint64_t get64(const Bytes &b, size_t i)
{
    return (uint64_t(get(b, i)) << 32) | get(b, i + 4);
}

static void blob(Bytes &b, const void *data, unsigned size)
{
    word(b, size);
    size_t start = b.size();
    b.resize(start + ((size + 3) & ~3u), 0);
    memcpy(b.data() + start, data, size);
}

static Bytes handle(const std::string &path)
{
    auto *h = GetFileHandle(path.c_str());
    CHECK(h);
    Bytes b;
    blob(b, h, NFS3_FHSIZE);
    return b;
}

static Bytes request(unsigned procedure, const Bytes &args, unsigned expected, CNFS3Prog &target = program)
{
    CSocketStream stream;
    memcpy(stream.GetInput(), args.data(), args.size());
    stream.SetInputSize((unsigned)args.size());
    char remote[] = "127.0.0.1";
    ProcessParam param = {3, procedure, remote};
    CHECK(target.Process(&stream, &stream, &param) == PRC_OK);
    Bytes result(stream.GetOutput(), stream.GetOutput() + stream.GetOutputSize());
    if (get(result, 0) != expected)
        fprintf(stderr, "procedure %u: expected %u, got %u\n", procedure, expected, get(result, 0));
    CHECK(get(result, 0) == expected);
    return result;
}

static Bytes create(const char *name, unsigned mode, unsigned status, unsigned verifier = 42, bool truncate = false)
{
    Bytes b = directory;
    blob(b, name, (unsigned)strlen(name));
    word(b, mode);
    if (mode == 2) {
        word(b, 123); word(b, verifier);
    } else {
        for (int i = 0; i < 3; ++i) word(b, 0);
        word(b, truncate);
        if (truncate) { word(b, 0); word(b, 0); }
        word(b, 0); word(b, 0);
    }
    return request(8, b, status);
}

static Bytes writeRequest(Bytes b, unsigned stable, unsigned status, unsigned count,
                          uint64_t offset, const char *payload, unsigned payloadLength)
{
    word64(b, offset); word(b, count); word(b, stable);
    blob(b, payload, payloadLength);
    return request(7, b, status);
}

static Bytes writeVerifier(const Bytes &reply, unsigned expectedWritten)
{
    CHECK(reply.size() >= 16 && get(reply, reply.size()-16) == expectedWritten);
    CHECK(get(reply, reply.size()-12) == 2); // FILE_SYNC, including UNSTABLE requests
    return Bytes(reply.end()-8, reply.end());
}

static Bytes writeData(const Bytes &file, unsigned stable, unsigned status, unsigned count = 4,
                       uint64_t offset = 0, const char (&payload)[5] = "DATA",
                       unsigned payloadLength = 4, unsigned expectedWritten = 4)
{
    const auto reply = writeRequest(file, stable, status, count, offset, payload, payloadLength);
    return status ? Bytes{} : writeVerifier(reply, expectedWritten);
}

static Bytes commit(Bytes b, unsigned status)
{
    word(b, 0); word(b, 1); word(b, 2);
    Bytes reply = request(21, b, status);
    if (status) { CHECK(reply.size() == 12); return {}; }
    return Bytes(reply.end()-8, reply.end());
}

static void renameEntry(const char *src, const char *dst, unsigned status)
{
    Bytes b;
    for (auto name : {src, dst}) {
        b.insert(b.end(), directory.begin(), directory.end());
        blob(b, name, (unsigned)strlen(name));
    }
    request(14, b, status);
}

static std::string contents(const std::string &path)
{
    char buffer[128];
    FILE *f = fopen(path.c_str(), "rb");
    CHECK(f);
    size_t n = fread(buffer, 1, sizeof(buffer), f);
    CHECK(!ferror(f) && fclose(f) == 0);
    return std::string(buffer, n);
}

static void checkCaseRename(const Bytes &original)
{
    // UNCHECKED opens an existing entry even when its spelling differs.
    const auto reopened = create("FIRST", 0, 0);
    CHECK(get(reopened, 4) == 1 && reopened.size() >= 8 + original.size());
    const Bytes reopenedHandle(reopened.begin() + 8, reopened.begin() + 8 + original.size());
    moveFault = MoveFault::ChangeCreationTime;
    renameEntry("FIRST", "temporary", 0);
    request(1, reopenedHandle, 0);
    CHECK(reopenedHandle == original);
    renameEntry("temporary", "first", 0);
    renameEntry("first", "First", 0);
    Bytes lookup = directory;
    blob(lookup, "First", 5);
    const auto result = request(3, lookup, 0);
    CHECK(result.size() >= original.size() + 4);
    CHECK(memcmp(result.data() + 4, original.data(), original.size()) == 0);
    CHECK(contents(root + "\\First") == "DATA");
    const auto config = request(20, directory, 0);
    CHECK(get(config, config.size() - 8) && get(config, config.size() - 4));
    lookup = directory;
    blob(lookup, "fIrSt", 5);
    const auto mixed = request(3, lookup, 0);
    CHECK(mixed.size() >= original.size() + 4);
    CHECK(memcmp(mixed.data() + 4, original.data(), original.size()) == 0);
    for (const char *literal : {"F*", "F?rst", "*.sh", "*.c"}) {
        lookup = directory;
        blob(lookup, literal, static_cast<unsigned>(strlen(literal)));
        const auto missing = request(3, lookup, 2);
        CHECK(missing.size() == 92 && get(missing, 4) == 1 && get(missing, 8) == 2);
        const auto removed = request(12, lookup, 2);
        CHECK(removed.size() == 12 && !get(removed, 4) && !get(removed, 8));
    }
    CHECK(contents(root + "\\First") == "DATA"); // No wildcard expansion.

    Bytes args = directory;
    for (int i = 0; i < 4; ++i) word(args, 0);
    word(args, 4096);
    const Bytes page = request(16, args, 0);
    size_t pos = 8 + (get(page, 4) ? 84 : 0) + 8;
    bool found = false;
    while (get(page, pos)) {
        pos += 4 + 8; // entry present, fileid
        unsigned length = get(page, pos);
        pos += 4;
        CHECK(length <= page.size() - pos);
        std::string name(page.begin() + pos, page.begin() + pos + length);
        CHECK(name != "first");
        if (name == "First") found = true;
        pos += ((length + 3) & ~3u) + 8;
    }
    CHECK(found && get(page, pos + 4)); // all entries fit in one page
    renameEntry("First", "first", 0);
    CHECK(handle(root + "\\first") == original);
    puts("PASS case-only RENAME: LOOKUP, READDIR, original handle and contents");
}

static void save(const std::string &path, const void *data, size_t length)
{
    FILE *f = fopen(path.c_str(), "wb");
    CHECK(f && fwrite(data, 1, length, f) == length && fclose(f) == 0);
}

static Bytes entry(const char *name)
{
    Bytes b = directory;
    blob(b, name, (unsigned)strlen(name));
    return b;
}

static Bytes lookup(const char *name)
{
    const auto reply = request(3, entry(name), 0);
    CHECK(get(reply, 4) == NFS3_FHSIZE && reply.size() >= 8 + NFS3_FHSIZE);
    return Bytes(reply.begin() + 4, reply.begin() + 8 + NFS3_FHSIZE);
}

#ifdef WINNFSD_RPC_TEST
static HANDLE retryStarted, otherFinished;
static bool overlapped;

void NfsTestRetryDelay(unsigned delay)
{
    CHECK(delay == 1 && SetEvent(retryStarted));
    overlapped = WaitForSingleObject(otherFinished, 5000) == WAIT_OBJECT_0;
}

class TestServer : public CRPCServer {
public:
    using CRPCServer::Process;
    void call(unsigned procedure, const Bytes &args, unsigned status, unsigned prog = 100003, unsigned version = 3) {
        Bytes input;
        const unsigned xid = 100 + procedure;
        for (unsigned value : {xid, 0u, 2u, prog, version, procedure, 0u, 0u, 0u, 0u})
            word(input, value);
        input.insert(input.end(), args.begin(), args.end());
        CSocketStream stream;
        memcpy(stream.GetInput(), input.data(), input.size());
        stream.SetInputSize((unsigned)input.size());
        char host[] = "127.0.0.1";
        CHECK(Process(SOCK_DGRAM, &stream, &stream, host) == PRC_OK);
        const Bytes reply(stream.GetOutput(), stream.GetOutput() + stream.GetOutputSize());
        CHECK(get(reply, 0) == xid && get(reply, 20) == 0);
        if (procedure == 0) { CHECK(reply.size() == 24); return; }
        CHECK(get(reply, 24) == status);
        if (procedure == 1) CHECK(reply.size() == 112 && get(reply, 28) == 2);
    }
};

static void checkReplyLimits()
{
    struct LargeReply : CRPCProg {
        unsigned size = 0;
        int Process(IInputStream *, IOutputStream *out, ProcessParam *) override {
            Bytes data(size);
            out->Write(data.data(), size);
            return PRC_OK;
        }
    } program;
    TestServer server;
    server.Set(100005, &program);
    CSocketStream stream;
    char host[] = "127.0.0.1";
    for (int type : {SOCK_STREAM, SOCK_DGRAM}) {
        const unsigned marker = type == SOCK_STREAM ? 4 : 0;
        const unsigned limit = marker ? stream.GetBufferSize() : 65504; // largest aligned UDP reply
        Bytes input;
        if (marker) word(input, 0x80000028);
        for (unsigned value : {123u, 0u, 2u, 100005u, 3u, 2u, 0u, 0u, 0u, 0u}) word(input, value);
        memcpy(stream.GetInput(), input.data(), input.size());
        for (unsigned extra : {0u, 4u}) {
            stream.Reset();
            stream.SetInputSize(static_cast<unsigned>(input.size()));
            program.size = limit - marker - 24 + extra;
            CHECK(server.Process(type, &stream, &stream, host) == (extra ? PRC_SYSTEM_ERR : PRC_OK));
            CHECK(stream.Good() && stream.GetOutputSize() == (extra ? marker + 24 : limit));
            const Bytes reply(stream.GetOutput(), stream.GetOutput() + stream.GetOutputSize());
            if (marker) CHECK(get(reply, 0) == 0x80000000u + reply.size() - marker);
            CHECK(get(reply, marker) == 123 && get(reply, marker + 20) == (extra ? 5u : 0u));
        }
    }
    puts("PASS RPC reply limits: complete reply or SYSTEM_ERR over TCP and UDP");
}

static void checkIndependentRpc()
{
    CNFSProg nfs;
    CPortmapProg portmap;
    TestServer server;
    server.Set(100003, &nfs);
    server.Set(100000, &portmap);
    server.SetLogOn(false);
    const auto path = root + "\\dispatch";
    save(path, "old", 3);
    Bytes args = lookup("dispatch");
    word64(args, 0); word(args, 3); word(args, 2); blob(args, "new", 3);
    HANDLE ready = CreateEvent(NULL, TRUE, FALSE, NULL);
    HANDLE release = CreateEvent(NULL, TRUE, FALSE, NULL);
    CHECK(ready && release);
    bool concurrent = false;
    std::thread writer([&] {
        beforeWrite = [&] {
            SetEvent(ready);
            concurrent = WaitForSingleObject(release, 5000) == WAIT_OBJECT_0;
        };
        server.call(7, args, 0);
    });
    const bool waiting = WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0;
    if (waiting) {
        server.call(0, {}, 0, 100000, 2);
        const auto mounted = GetMountHandle(root.c_str());
        CHECK(mounted && !memcmp(mounted, directory.data() + 4, NFS3_FHSIZE));
        server.call(1, directory, 0);
    }
    SetEvent(release);
    writer.join();
    CloseHandle(ready);
    CloseHandle(release);
    CHECK(waiting && concurrent && contents(path) == "new");
    request(12, entry("dispatch"), 0);
    puts("PASS RPC: portmapper NULL, mount handle and NFS GETATTR complete during a paused WRITE");
}

static void checkRenameRetry(bool invalidateParent)
{
    TestServer server;
    server.Set(100003, &program);
    auto parent = root + "\\retry";
    CHECK(CreateDirectoryA(parent.c_str(), NULL));
    const auto parentHandle = handle(parent);
    const auto src = parent + "\\retry-from", dst = parent + "\\retry-to";
    save(src, "A", 1);
    save(dst, "B", 1);
    Bytes args;
    for (auto name : {"retry-from", "retry-to"}) {
        args.insert(args.end(), parentHandle.begin(), parentHandle.end());
        blob(args, name, (unsigned)strlen(name));
    }
    retryStarted = CreateEvent(NULL, TRUE, FALSE, NULL);
    otherFinished = CreateEvent(NULL, TRUE, FALSE, NULL);
    CHECK(retryStarted && otherFinished);
    moveFault = MoveFault::DenyOnce;
    overlapped = false;
    std::thread rename([&] { server.call(14, args, invalidateParent ? 13 : 0); });
    const bool waiting = WaitForSingleObject(retryStarted, 5000) == WAIT_OBJECT_0;
    if (waiting) server.call(1, directory, 0);
    if (waiting && invalidateParent) {
        // The names and file indexes still match, but the original parent
        // handle no longer authorizes resuming this operation.
        extern void RemovePathFromFileTable(char *);
        RemovePathFromFileTable(&parent[0]);
    }
    SetEvent(otherFinished);
    rename.join();
    CloseHandle(retryStarted);
    CloseHandle(otherFinished);
    CHECK(waiting && overlapped && contents(dst) == (invalidateParent ? "B" : "A"));
    if (invalidateParent) CHECK(contents(src) == "A" && DeleteFileA(src.c_str()));
    CHECK(DeleteFileA(dst.c_str()) && RemoveFolder(parent.c_str()) == 0);
}
#endif

static void checkDirectoryReplacement()
{
    const auto src = root + "\\rename-src", dst = root + "\\rename-dst";
    CHECK(CreateDirectoryA(src.c_str(), NULL) && CreateDirectoryA(dst.c_str(), NULL));
    save(src + "\\child", "MOVE", 4);
    save(dst + "\\keep", "KEEP", 4);
    const auto source = lookup("rename-src"), target = lookup("rename-dst");
    const auto child = handle(src + "\\child");
    renameEntry("rename-src", "first", 17);
    renameEntry("first", "rename-dst", 17);
    renameEntry("rename-src", "rename-dst", 17);
    CHECK(lookup("rename-src") == source && lookup("rename-dst") == target);
    CHECK(contents(src + "\\child") == "MOVE" && contents(dst + "\\keep") == "KEEP");
    CHECK(DeleteFileA((dst + "\\keep").c_str()));
    renameEntry("rename-src", "rename-dst", 0);
    request(3, entry("rename-src"), 2);
    request(1, target, 70);
    CHECK(lookup("rename-dst") == source && handle(dst + "\\child") == child);
    request(1, child, 0);
    CHECK(contents(dst + "\\child") == "MOVE");
    CHECK(RemoveFile((dst + "\\child").c_str()) == ERROR_SUCCESS);
    request(13, entry("rename-dst"), 0);
    puts("PASS RENAME directory: reject mixed types and nonempty target, replace empty target, preserve subtree handles");
}

static void checkCrossExportRename()
{
    const auto parent = directory;
    const auto other = root + "-other";
    CHECK(CreateDirectoryA(other.c_str(), NULL));
    RegisterNfsExportRoot(other.c_str());
    const auto dest = handle(other);
    CHECK(CreateDirectoryA((root + "\\folder").c_str(), NULL));
    save(root + "\\folder\\leaf", "ok", 2);
    auto args = entry("folder");
    const auto folder = lookup("folder");
    directory = folder;
    const auto leaf = lookup("leaf");
    args.insert(args.end(), dest.begin(), dest.end());
    blob(args, "new", 3);
    request(14, args, 0);
    request(1, folder, 0);
    request(1, leaf, 0);
    directory = dest;
    CHECK(lookup("new") == folder);
    directory = folder;
    CHECK(lookup("leaf") == leaf && contents(other + "\\new\\leaf") == "ok");
    request(12, entry("leaf"), 0);
    directory = dest;
    request(13, entry("new"), 0);
    directory = parent;
    request(3, entry("folder"), 2);
    CHECK(RemoveDirectoryA(other.c_str()));
    puts("PASS cross-export RENAME preserves folder and descendant handles");
}

static void checkLinkIds(const Bytes &file, const Bytes &alias)
{
    const auto a = request(1, file, 0), b = request(1, alias, 0);
    CHECK(get(a, 12) == 2 && get(b, 12) == 2);
    CHECK(get64(a, 48) == get64(b, 48) && get64(a, 56) == get64(b, 56));
    for (unsigned proc : {16u, 17u}) {
        Bytes args = directory;
        for (int i = 0; i < 4; ++i) word(args, 0);
        word(args, 4096);
        if (proc == 17) word(args, 4096);
        const auto page = request(proc, args, 0);
        size_t pos = 8 + (get(page, 4) ? 84 : 0) + 8;
        unsigned found = 0;
        while (get(page, pos)) {
            const auto id = get64(page, pos + 4);
            const auto length = get(page, pos + 12);
            pos += 16;
            CHECK(length <= page.size() - pos);
            const std::string name(page.begin() + pos, page.begin() + pos + length);
            if (name == "first" || name == "alias") {
                CHECK(id == get64(a, 56));
                found |= name == "first" ? 1 : 2;
            }
            pos += ((length + 3) & ~3u) + 8;
            if (proc == 17) {
                if (get(page, pos)) {
                    CHECK(get64(page, pos + 56) == id);
                    pos += 84;
                }
                pos += 4;
                if (get(page, pos)) pos += 4 + ((get(page, pos + 4) + 3) & ~3u);
                pos += 4;
            }
        }
        CHECK(found == 3);
    }
}

static void setModificationTime(const std::string &path, unsigned seconds, unsigned nanoseconds)
{
    const ULONGLONG ticks = 116444736000000000ULL + seconds * 10000000ULL + nanoseconds / 100;
    const FILETIME time = {static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
    HANDLE file = CreateFileA(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    CHECK(SetFileTime(file, NULL, NULL, &time) && CloseHandle(file));
}

static bool resizeDuringRequest;
static bool replaceDuringRequest;

void NfsTestBeforeAttributes()
{
    if (replaceDuringRequest) {
        replaceDuringRequest = false;
        const auto path = root + "\\metadata";
        CHECK(MoveFileA(path.c_str(), (path + "-old").c_str()));
        save(path, "NEW", 3);
        return;
    }
    if (!resizeDuringRequest) return;
    resizeDuringRequest = false;
    const auto path = root + "\\metadata";
    save(path, "RESIZED", 7);
    setModificationTime(path, 1700000000, 876543200);
    setModificationTime(root, 1700000001, 123456700);
}

static void checkMetadata()
{
    const auto path = root + "\\metadata";
    save(path, "DATA", 4);
    auto file = lookup("metadata");
    HANDLE native = CreateFileA(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, 0, NULL);
    BY_HANDLE_FILE_INFORMATION info;
    CHECK(native != INVALID_HANDLE_VALUE && GetFileInformationByHandle(native, &info) && CloseHandle(native));
    const uint64_t id = (uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    Bytes access = file;
    word(access, 1);
    const auto attrs = request(1, file, 0);
    CHECK(get(attrs, 28) == 4 && get64(attrs, 56) == id && get64(attrs, 48) == info.dwVolumeSerialNumber);
    save(path, "CHANGED", 7);
    const auto updated = request(1, file, 0);
    CHECK(get(updated, 28) == 7 && get64(updated, 56) == id);
    pathResolutions = 0;
    const auto result = request(3, entry("metadata"), 0);
    CHECK(pathResolutions == 2); // Validate the parent and the opened child once each.
    const size_t object = 4 + file.size();
    CHECK(get(result, object) == 1 && get(result, object + 28) == 7 && get64(result, object + 56) == id);
    CHECK(get(result, object + 88) == 1 && get(result, object + 92) == 2); // Parent directory.
    pathResolutions = 0;
    const auto reply = request(4, access, 0);
    CHECK(pathResolutions == 1); // The same handle supplies identity and attributes.
    CHECK(get(reply, 4) == 1 && get(reply, 32) == 7 && get64(reply, 60) == id);
    CHECK(get(reply, 92) == 1);
    const auto missing = request(3, entry("metadata-missing"), 2);
    CHECK(missing.size() == 92 && get(missing, 4) == 1 && get(missing, 8) == 2);
    Bytes noAccess = file;
    word(noAccess, 0);
    const auto none = request(4, noAccess, 0);
    CHECK(none.size() == 96 && get64(none, 60) == id && get(none, 92) == 0);

    auto granted = [](Bytes object, unsigned mask) {
        word(object, mask);
        const auto result = request(4, object, 0);
        CHECK(result.size() == 96 && get(result, 4) == 1);
        return get(result, 92);
    };
    CHECK(granted(file, 0xffffffffu) == 0x3d); // No LOOKUP on files.
    CHECK(granted(directory, 0xffffffffu) == 0x1f); // No EXECUTE on directories.
    CHECK(granted(file, 4) == 4 && granted(file, 8) == 8);
    CHECK(granted(directory, 0x80000020u) == 0);
    deniedAccess = FILE_DELETE_CHILD;
    accessOpens = 0;
    CHECK(granted(directory, 0x1f) == 0x0b);
    CHECK(accessOpens == 4); // Full, reduced, then MODIFY and DELETE individually.
    accessOpens = 0;
    CHECK(granted(directory, 0x10) == 0 && accessOpens == 2); // No empty subset retry.
    for (unsigned mask = 0; mask <= 0x1f; ++mask)
        CHECK(granted(directory, mask) == (mask & 0x0b));
    // A different denial defeats the subset. DELETE must still be checked.
    deniedAccess = FILE_ADD_FILE;
    CHECK(granted(directory, 0x1f) == 0x13);
    deniedAccess = 0;
    accessOpens = 0;
    CHECK(granted(directory, 0x1f) == 0x1f && accessOpens == 1);
    puts("PASS ACCESS: directory subset, independent grants and recovery");
    HANDLE reader = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(reader != INVALID_HANDLE_VALUE);
    CHECK(granted(file, 0x1d) == 1); // Sharing denies writes and deletion, not READ.
    CHECK(granted(file, 0x3d) == 0x21);
    CHECK(granted(file, 0x2d) == 0x21);
    CHECK(granted(file, 0x0c) == 0);
    CHECK(CloseHandle(reader));
    HANDLE exclusive = CreateFileA(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(exclusive != INVALID_HANDLE_VALUE);
    CHECK(granted(file, 0x3d) == 0);
    CHECK(CloseHandle(exclusive));
    CHECK(granted(file, 0x1d) == 0x1d);
    // Observe the next open's prediction without a LOOKUP refreshing it.
    auto checkHint = [&](bool readOnly) {
        DWORD observed = INVALID_FILE_ATTRIBUTES;
        NfsAccessProbe probe{
            [&](DWORD hint) { observed = hint; return DWORD(0); },
            [](NfsMetadata &) {}
        };
        std::string name;
        CHECK(OpenNfsAttributes(file.data() + 4, name, &probe));
        CHECK(observed != INVALID_FILE_ATTRIBUTES);
        CHECK(bool(observed & FILE_ATTRIBUTE_READONLY) == readOnly);
    };
    CHECK(SetFileAttributesA(path.c_str(), FILE_ATTRIBUTE_READONLY));
    CHECK(granted(file, 0x2d) == 0x21);
    checkHint(true);
    CHECK(SetFileAttributesA(path.c_str(), FILE_ATTRIBUTE_NORMAL));
    CHECK(granted(file, 0x2d) == 0x2d);
    checkHint(false);
    CHECK(lookup("metadata") == file);
    puts("PASS ACCESS: object type, unknown bits, partial grant and recovery");

    // Resize after opening the file, with both mtimes in the same second.
    for (unsigned procedure : {1u, 4u, 3u}) {
        save(path, "DATA", 4);
        setModificationTime(path, 1700000000, 123456700);
        setModificationTime(root, 1700000001, 0);
        resizeDuringRequest = true;
        const auto raced = request(procedure, procedure == 1 ? file : procedure == 4 ? access : entry("metadata"), 0);
        const size_t offset = procedure == 1 ? 0 : procedure == 4 ? 4 : object;
        CHECK(!resizeDuringRequest && get(raced, offset + 28) == 7);
        CHECK(get(raced, offset + 72) == 1700000000 && get(raced, offset + 76) == 876543200);
        CHECK(get(raced, offset + 80) != 1700000000);
        if (procedure == 3) {
            const size_t parent = object + 88;
            CHECK(get(raced, parent) == 1 && get(raced, parent + 76) == 123456700);
        }
    }

    // Replace the name after the validated metadata open, before reading attributes.
    const auto moved = path + "-old";
    for (unsigned procedure : {19u, 20u}) {
        replaceDuringRequest = true;
        const auto reply = request(procedure, file, 0);
        CHECK(!replaceDuringRequest && reply.size() == (procedure == 19 ? 140 : 116));
        CHECK(get(reply, 4) == 1 && get64(reply, 28) == 7 && get64(reply, 60) == id);
        CHECK(DeleteFileA(path.c_str()) && MoveFileA(moved.c_str(), path.c_str()));
    }
    puts("PASS FSINFO and PATHCONF: original file ID and size during host replacement");
    replaceDuringRequest = true;
    const auto replaced = request(4, access, 70);
    CHECK(!replaceDuringRequest && replaced.size() == 8 && get(replaced, 4) == 0);
    CHECK(DeleteFileA(path.c_str()) && MoveFileA(moved.c_str(), path.c_str()));
    CHECK(granted(file, 1) == 1);
    puts("PASS ACCESS: replacement during rights check returns STALE without a grant");
    CHECK(MoveFileA(path.c_str(), moved.c_str()));
    save(path, "NEW", 3);
    CHECK(request(1, file, 70).size() == 4);
    CHECK(get(request(4, access, 70), 4) == 0);
    CHECK(lookup("metadata") != file);
    CHECK(DeleteFileA(path.c_str()) && DeleteFileA(moved.c_str()));
    puts("PASS GETATTR and ACCESS: live size, consistent fileid and stale replacement");
}

static void checkTimestampPrecision()
{
    constexpr unsigned second = 1700000000;
    const std::string path = root + "\\timestamp";
    save(path, "AAAA", 4);
    setModificationTime(path, second, 123456700);
    const Bytes file = lookup("timestamp");
    const auto before = request(1, file, 0);
    CHECK(get(before, 72) == second && get(before, 76) == 123456700);

    save(path, "BBBB", 4);
    setModificationTime(path, second, 876543200);
    const auto after = request(1, file, 0);
    CHECK(get(after, 28) == 4 && get(after, 72) == second && get(after, 76) == 876543200);
    CHECK(get(after, 80) != second); // NTFS change time reflects the recent update, not the backdated mtime.

    // A no-op SETATTR returns file WCC. Its before/after timestamps must agree with GETATTR.
    Bytes args = file;
    for (int i = 0; i < 7; ++i) word(args, 0);
    const auto wcc = request(2, args, 0);
    CHECK(get(wcc, 4) == 1 && get(wcc, 32) == 1);
    CHECK(!memcmp(wcc.data() + 16, after.data() + 72, 16));
    CHECK(!memcmp(wcc.data() + 104, after.data() + 72, 16));

    setModificationTime(root, second, 654321000);
    const auto removed = request(12, entry("timestamp"), 0);
    CHECK(get(removed, 4) == 1 && get(removed, 16) == second && get(removed, 20) == 654321000);
    puts("PASS GETATTR and WCC preserve subsecond timestamps for files and directories");
}

static Bytes readRange(Bytes args, uint64_t offset, unsigned count, unsigned status,
                       uint64_t fileSize)
{
    word64(args, offset);
    word(args, count);
    const auto reply = request(6, args, status);
    const size_t pos = 8 + (get(reply, 4) ? 84 : 0);
    CHECK(reply.size() >= pos);
    if (!status) CHECK(get(reply, 4) == 1 && get64(reply, 28) == fileSize);
    return Bytes(reply.begin() + pos, reply.end());
}

static void checkFsstat()
{
    save(root + "\\fsstat-file", "data", 4);
    const auto file = lookup("fsstat-file");
    for (const auto &handle : {directory, file}) {
        const auto stat = request(18, handle, 0);
        CHECK(stat.size() == 144 && get(stat, 4) == 1 && get(stat, 8) == (handle == directory ? 2 : 1));
        CHECK(get64(stat, 92) == 0x400000004ULL && get64(stat, 100) == 0x200000002ULL);
        CHECK(get64(stat, 108) == 0x100000001ULL);
    }
    diskSpaceFailure = true;
    const auto failed = request(18, file, 5);
    diskSpaceFailure = false;
    CHECK(failed.size() == 92 && get(failed, 4) == 1 && get(failed, 8) == 1);
    request(12, entry("fsstat-file"), 0);
    puts("PASS FSSTAT: directory and file handles, distinct 64-bit free and available space, disk error");
}

enum class DeleteFault { None, Denied, Disappeared };
static DeleteFault deleteFault;

BOOL NfsTestDeleteFile(const char *path)
{
    if (deleteFault == DeleteFault::Denied) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (deleteFault == DeleteFault::Disappeared) CHECK(DeleteFileA(path));
    return DeleteFileA(path);
}

static void checkRegularFileType()
{
    const auto path = root + "\\plain-attrs";
    save(path, "DATA", 4);
    for (DWORD flags : {FILE_ATTRIBUTE_READONLY, FILE_ATTRIBUTE_HIDDEN}) {
        CHECK(SetFileAttributesA(path.c_str(), flags));
        const DWORD actual = GetFileAttributesA(path.c_str());
        CHECK((actual & flags) && !(actual & (FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_NORMAL)));
        const auto reply = request(3, entry("plain-attrs"), 0);
        CHECK(get(reply, 4) == 64 && get(reply, 72) == 1 && get(reply, 76) == 1);
        const Bytes file(reply.begin() + 4, reply.begin() + 72);
        CHECK(get(request(1, file, 0), 4) == 1); // NF3REG
    }
    CHECK(SetFileAttributesA(path.c_str(), FILE_ATTRIBUTE_NORMAL));
    request(12, entry("plain-attrs"), 0);
    puts("PASS GETATTR/LOOKUP: read-only and hidden files without ARCHIVE are regular");
}

static thread_local DWORD openError;
DWORD NfsTestOpenError(const char *) { return openError; }

static thread_local std::function<void()> conflictReopened;
void NfsTestConflictReopened()
{
    if (conflictReopened) conflictReopened();
}

enum class ConflictAction { PublishWinner, RetireOriginal };

static void checkLookupConflict(ConflictAction action)
{
    const auto path = root + "\\conflict";
    auto replace = [&](const char *bytes) {
        save(path + ".tmp", bytes, strlen(bytes));
        CHECK(MoveFileExA((path + ".tmp").c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
    };
    replace("old");
    const auto original = lookup("conflict");
    replace("first");
    NfsFile paused(CreateEvent(nullptr, TRUE, FALSE, nullptr));
    NfsFile resume(CreateEvent(nullptr, TRUE, FALSE, nullptr));
    CHECK(paused && resume);
    Bytes reply;
    std::thread pending([&] {
        conflictReopened = [&] {
            CHECK(SetEvent(paused.get()));
            CHECK(WaitForSingleObject(resume.get(), 5000) == WAIT_OBJECT_0);
        };
        reply = request(3, entry("conflict"), 0);
    });
    CHECK(WaitForSingleObject(paused.get(), 5000) == WAIT_OBJECT_0);
    request(1, directory, 0);
    // The pending request still has the first replacement open. Move
    // it aside rather than requiring POSIX replacement of an open file.
    CHECK(MoveFileA(path.c_str(), (path + ".away").c_str()));
    replace("winner");
    Bytes winner;
    if (action == ConflictAction::PublishWinner) {
        winner = lookup("conflict");
    } else {
        // GETATTR detects the replacement and retires the old slot without
        // publishing a new one. The pending open still names ".away".
        request(1, original, 70);
    }
    CHECK(SetEvent(resume.get()));
    CHECK(WaitForSingleObject(pending.native_handle(), 5000) == WAIT_OBJECT_0);
    pending.join();
    const size_t attrs = 8 + NFS3_FHSIZE;
    CHECK(get(reply, 4) == NFS3_FHSIZE && get(reply, attrs) == 1);
    CHECK(get64(reply, attrs + 24) == 6); // The earlier open held five bytes.
    const Bytes result(reply.begin() + 4, reply.begin() + attrs);
    if (action == ConflictAction::PublishWinner) CHECK(result == winner);
    CHECK(result != original && get64(request(1, result, 0), 24) == 6);
    const auto data = readRange(result, 0, 6, 0, 6);
    CHECK(data.size() == 20 && get(data, 0) == 6 && get(data, 4) == 1);
    CHECK(get(data, 8) == 6 && !memcmp(data.data() + 12, "winner", 6));
    CHECK(lookup("conflict") == result);
    request(1, original, 70);
    request(12, entry("conflict"), 0);
    CHECK(DeleteFileA((path + ".away").c_str()));
    puts(action == ConflictAction::PublishWinner
         ? "PASS LOOKUP: independent GETATTR and newer publication during conflict reopen"
         : "PASS LOOKUP: stale GETATTR retired the slot during conflict reopen");
}

static void checkOpenFailures()
{
    const auto path = root + "\\open-fault";
    save(path, "DATA", 4);
    const auto file = lookup("open-fault");
    for (const auto &failure : {std::pair<DWORD, unsigned>{ERROR_BAD_NET_RESP, 5},
                                {ERROR_SHARING_VIOLATION, 13}, {ERROR_ACCESS_DENIED, 13}}) {
        openError = failure.first;
        const auto status = failure.second;
        CHECK(request(1, file, status).size() == 4);
        Bytes access = file;
        word(access, 1);
        CHECK(request(4, access, status).size() == 8);
        Bytes setattr = file;
        for (int i = 0; i < 7; ++i) word(setattr, 0);
        CHECK(request(2, setattr, status).size() == 12);
        for (unsigned proc : {5u, 18u, 19u, 20u}) CHECK(request(proc, file, status).size() == 8);
        Bytes range = file;
        word64(range, 0); word(range, 4);
        request(6, range, status);
        CHECK(request(21, range, status).size() == 12);
        CHECK(writeRequest(file, 2, status, 1, 0, "x", 1).size() == 12);
        CHECK(request(3, entry("open-fault"), status).size() == 8);
        Bytes listing = directory;
        word64(listing, 0); word64(listing, 0); word(listing, 4096);
        CHECK(request(16, listing, status).size() == 8);
        word(listing, 4096);
        CHECK(request(17, listing, status).size() == 8);
        openError = ERROR_SUCCESS;
        CHECK(lookup("open-fault") == file && get64(request(1, file, 0), 24) == 4);
        CHECK(contents(path) == "DATA");
    }
    // Fail path resolution on the validated metadata open, then separately
    // on the final data open. Neither case may perform the write.
    for (unsigned attempt : {1u, 2u}) {
        failResolution = attempt;
        writeRequest(file, 2, 5, 1, 0, "x", 1);
        CHECK(!failResolution && contents(path) == "DATA" && lookup("open-fault") == file);
    }
    request(12, entry("open-fault"), 0);
    request(1, file, 70);
    puts("PASS transient metadata failures: IO/ACCES, unchanged handle after recovery, STALE after removal");
}

static bool replaceCreatedEntry;
void NfsTestAfterEntryHandle(const char *path)
{
    if (!replaceCreatedEntry) return;
    replaceCreatedEntry = false;
    CHECK(MoveFileA(path, (root + "\\original-entry").c_str()));
    save(path, "NEW", 3);
}

static void checkCreatedIdentity()
{
    const auto old = root + "\\original-entry";
    for (unsigned proc : {9u, 10u}) {
        auto args = entry("created-entry");
        for (int i = 0; i < 6; ++i) word(args, 0);
        if (proc == 10) blob(args, "missing", 7);
        replaceCreatedEntry = true;
        const auto reply = request(proc, args, 0);
        CHECK(!replaceCreatedEntry && get(reply, 4) == 1 && get(reply, 8) == 64);
        CHECK(get(reply, 76) == 1 && get(reply, 80) == (proc == 9 ? 2 : 5));
        CHECK(get64(reply, 132) == GetFileID(old.c_str()));
        const Bytes original(reply.begin() + 8, reply.begin() + 76);
        const auto replacement = lookup("created-entry");
        CHECK(original != replacement && contents(root + "\\created-entry") == "NEW");
        request(1, original, 70);
        request(12, entry("created-entry"), 0);
        CHECK(proc == 9 ? RemoveDirectoryA(old.c_str()) : DeleteFileA(old.c_str()));
    }
    puts("PASS MKDIR/SYMLINK: returned handle and attributes belong to the same entry during replacement");
}

static std::function<void()> competingMkdir;
BOOL NfsTestCreateDirectory(const char *path, LPSECURITY_ATTRIBUTES attrs)
{
    if (!competingMkdir) return CreateDirectoryA(path, attrs);
    competingMkdir();
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

static thread_local unsigned createOpens;
static thread_local bool denyCreateDelete;
static thread_local unsigned mkdirOpens;
bool NfsTestDenyMkdirDelete(DWORD access)
{
    ++mkdirOpens;
    return access && denyCreateDelete;
}
HANDLE NfsTestOpenForCreate(const char *path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES attrs,
                            DWORD disposition, DWORD flags, HANDLE templateFile)
{
    ++createOpens;
    if (denyCreateDelete && (access & DELETE)) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    return CreateFileA(path, access, share, attrs, disposition, flags, templateFile);
}

// Exercise the real timestamp and retry paths. The optional restricted
// share uses its own ACLs, never the simulated denial or test-side cleanup.
static void checkCreationRetry(bool restricted, bool realAcl)
{
    auto denied = [](const std::string &path, DWORD access) {
        HANDLE h = CreateFileA(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        CHECK(h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
    };
    if (realAcl) denied(root, FILE_DELETE_CHILD);
    denyCreateDelete = restricted && !realAcl;
    for (const char *name : {"guarded", "unchecked", "existing", "mkdir"}) {
        const bool dir = !strcmp(name, "mkdir"), existing = !strcmp(name, "existing");
        const bool guarded = !strcmp(name, "guarded");
        const auto path = root + "\\" + name;
        const auto proc = dir ? 9 : 8;
        auto args = entry(name);
        if (!dir) word(args, guarded);
        for (int i = 0; i < 3; ++i) word(args, 0);
        word(args, !dir);
        if (!dir) word64(args, 7);
        for (unsigned v : {0u, 2u, 1700000000u, 123456700u}) word(args, v);
        if (realAcl && !existing) {
            std::string successName = std::string(name) + "-ok";
            auto success = entry(successName.c_str());
            success.insert(success.end(), args.begin() + entry(name).size(), args.end());
            createOpens = mkdirOpens = 0;
            request(proc, success, 0);
            CHECK((dir ? mkdirOpens : createOpens) == 2);
            const auto attrs = request(1, lookup(successName.c_str()), 0);
            CHECK(get(attrs, 72) == 1700000000 && get(attrs, 76) == 123456700);
            denied(root + "\\" + successName, DELETE);
        }
        if (existing) save(path, "PRESERVE", 8);
        const auto original = existing ? lookup(name) : Bytes{};
        const auto parent = request(1, directory, 0);
        mkdirOpens = 0;
        fault = FailSetTime;
        createOpens = 0;
        const auto failed = request(proc, args, 5);
        CHECK(fault == None);
        CHECK((dir ? mkdirOpens : createOpens) == (restricted ? 2 : 1));
        CHECK(failed.size() == 120 && get(failed, 4) == 1);
        CHECK(get64(failed, 8) == get64(parent, 24));
        CHECK(get(failed, 32) == 1 && get64(failed, 88) == get64(parent, 56));
        const bool remains = restricted || existing;
        CHECK((GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) == remains);
        Bytes left;
        if (remains) {
            left = lookup(name);
            if (realAcl) denied(path, DELETE);
            if (!dir) CHECK(contents(path).size() == 7);
            if (existing) CHECK(original == left && contents(path) == "PRESERV");
        } else request(3, entry(name), 2);
        const bool duplicate = remains && (dir || guarded);
        request(proc, args, duplicate ? 17 : 0);
        const auto current = lookup(name);
        if (remains) CHECK(left == current);
        const auto attr = request(1, current, 0);
        if (!dir) CHECK(get64(attr, 24) == 7);
        if (!duplicate) CHECK(get(attr, 72) == 1700000000 && get(attr, 76) == 123456700);
        if (!realAcl) request(dir ? 13 : 12, entry(name), 0);
    }
    denyCreateDelete = false;
    printf("PASS creation retry: %s\n", realAcl ? "restricted ACL" :
           restricted ? "injected DELETE denial" : "rollback permitted");
}

static void checkCreationAttributes()
{
    program.SetUserID(1000, 1001);
    const unsigned when = 1700000000;
    auto make = [&](unsigned proc, unsigned mode, const char *name, unsigned ns, unsigned status) {
        Bytes args = entry(name);
        if (proc == 8) word(args, mode);
        for (unsigned value : {0600u, 42u, 43u}) {
            word(args, 1);
            word(args, value);
        }
        word(args, proc == 8);
        if (proc == 8) word64(args, 7);
        word(args, 2); word(args, when); word(args, 123456700);
        word(args, 2); word(args, when + 1); word(args, ns);
        return request(proc, args, status);
    };
    for (unsigned mode : {0u, 1u}) {
        fault = FailSetTime;
        const auto failed = make(8, mode, "failed-create", 200, 5);
        CHECK(fault == None);
        CHECK(failed.size() == 120 && get(failed, 4) == 1 && get(failed, 32) == 1);
        request(3, entry("failed-create"), 2);

        // A writable export may refuse the extra delete right used for rollback.
        denyCreateDelete = true;
        createOpens = 0;
        const auto created = make(8, mode, "write-only", 200, 0);
        CHECK(createOpens == 2 && get(created, 4) == 1);
        const auto file = lookup("write-only");
        CHECK(get64(request(1, file, 0), 24) == 7);
        make(8, 1, "write-only", 300, 17);
        CHECK(get(request(1, file, 0), 76) == 200);
        denyCreateDelete = false;
        request(12, entry("write-only"), 0);
    }
    for (unsigned procedure : {8u, 9u}) {
        const char *name = procedure == 8 ? "timed-file" : "timed-dir";
        make(procedure, 0, name, 1000000000, 22);
        request(3, entry(name), 2); // Reject invalid time before creating anything.
        const auto created = make(procedure, 1, name, 876543200, 0);
        CHECK(get(created, 4) == 1 && get(created, 8) == 64 && get(created, 76) == 1);
        CHECK(get(created, 148) == when + 1 && get(created, 152) == 876543200);
        const auto object = lookup(name);
        const auto attrs = request(1, object, 0);
        CHECK(get(attrs, 8) == 0777 && get(attrs, 16) == 1000 && get(attrs, 20) == 1001);
        CHECK(get(attrs, 64) == when && get(attrs, 68) == 123456700);
        CHECK(get(attrs, 72) == when + 1 && get(attrs, 76) == 876543200);
        if (procedure == 8) {
            CHECK(get64(attrs, 24) == 7);
            make(8, 1, name, 200, 17); // GUARDED must not touch the existing file.
            CHECK(get(request(1, object, 0), 76) == 876543200);
            createOpens = 0;
            make(8, 0, name, 300, 0);
            CHECK(createOpens == 1);
            CHECK(get(request(1, object, 0), 76) == 300);
            Bytes again = entry(name);
            word(again, 0); // UNCHECKED, keep size and atime, set mtime from the server clock.
            for (int i = 0; i < 5; ++i) word(again, 0);
            word(again, 1);
            request(8, again, 0);
            const auto updated = request(1, object, 0);
            CHECK(get64(updated, 24) == 7 && get(updated, 64) == when && get(updated, 72) > when + 1);

            const auto path = root + "\\" + name;
            save(path, "PRESERVE", 8);
            fault = FailSetTime;
            request(8, again, 5);
            CHECK(fault == None && lookup(name) == object && contents(path) == "PRESERVE");
            HANDLE host = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      NULL, OPEN_EXISTING, 0, NULL);
            CHECK(host != INVALID_HANDLE_VALUE);
            request(8, again, 0); // No size requested. Another writer can stay open.
            CHECK(CloseHandle(host));
            CHECK(lookup(name) == object && contents(path) == "PRESERVE");
        }
        request(procedure == 8 ? 12 : 13, entry(name), 0);
    }
    program.SetUserID(0, 0);
    puts("PASS CREATE: rollback, denied delete access, existing file identity, single open and shared writer");
    puts("PASS creation attributes: timestamps, size, fixed mode and ownership, invalid time");
}

static void checkMkdirRollback()
{
    const auto path = root + "\\timed-mkdir", moved = root + "\\moved-mkdir";
    auto args = entry("timed-mkdir");
    for (unsigned v : {0u, 0u, 0u, 0u, 0u, 2u, 1700000000u, 123456700u}) word(args, v);
    auto fail = [&] {
        fault = FailSetTime;
        const auto reply = request(9, args, 5);
        beforeSetTime = nullptr;
        CHECK(fault == None && reply.size() == 120);
        CHECK(get(reply, 4) == 1 && get(reply, 32) == 1);
        CHECK(get64(reply, 88) == GetFileID(root.c_str()));
    };

    fail();
    request(3, entry("timed-mkdir"), 2);
    const auto retried = request(9, args, 0);
    CHECK(get(retried, 148) == 1700000000 && get(retried, 152) == 123456700);
    request(9, args, 17);
    request(13, entry("timed-mkdir"), 0);

    // Host operations can run while the NFS namespace lock is held.
    beforeSetTime = [&] { save(path + "\\child", "KEEP", 4); };
    fail();
    CHECK(contents(path + "\\child") == "KEEP");
    CHECK(DeleteFileA((path + "\\child").c_str()));
    request(13, entry("timed-mkdir"), 0);

    uint64_t replacement = 0;
    auto replace = [&] {
        CHECK(MoveFileA(path.c_str(), moved.c_str()));
        CHECK(CreateDirectoryA(path.c_str(), NULL));
        replacement = GetFileID(path.c_str());
    };
    beforeSetTime = replace;
    fail();
    CHECK(replacement && GetFileID(path.c_str()) == replacement);
    CHECK(GetFileAttributesA(moved.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND);
    request(13, entry("timed-mkdir"), 0);

    // On success the replacement must not supply the optional handle or attributes.
    beforeSetTime = replace;
    const auto renamed = request(9, args, 0);
    beforeSetTime = nullptr;
    CHECK(renamed.size() == 128 && !get(renamed, 4) && !get(renamed, 8));
    CHECK(get(renamed, 12) && get(renamed, 40));
    const auto original = request(1, lookup("moved-mkdir"), 0);
    const auto other = request(1, lookup("timed-mkdir"), 0);
    CHECK(get(original, 72) == 1700000000 && get(original, 76) == 123456700);
    CHECK(get64(other, 56) == replacement && get64(other, 72) != get64(original, 72));
    request(13, entry("moved-mkdir"), 0);
    request(13, entry("timed-mkdir"), 0);
    puts("PASS MKDIR: timestamp failure, retry, original directory WCC, host child and replacement");
}

static void checkMkdir()
{
    auto args = entry("new-dir");
    for (int i = 0; i < 6; ++i) word(args, 0); // No attributes requested.
    // Another creator won. Its directory cannot prove our operation succeeded.
    competingMkdir = [] { CHECK(CreateDirectoryA((root + "\\new-dir").c_str(), NULL)); };
    const auto denied = request(9, args, 13);
    competingMkdir = nullptr;
    CHECK(denied.size() == 120 && get(denied, 4) == 1 && get(denied, 32) == 1);
    CHECK(request(9, args, 17).size() == 120); // EXIST
    request(13, entry("new-dir"), 0);

    const auto created = request(9, args, 0);
    CHECK(created.size() == 280 && get(created, 4) == 1 && get(created, 8) == 64);
    CHECK(Bytes(created.begin() + 8, created.begin() + 76) == lookup("new-dir"));
    CHECK(get(created, 76) == 1 && get(created, 80) == 2); // NF3DIR
    CHECK(get(created, 164) == 1 && get(created, 192) == 1);
    request(13, entry("new-dir"), 0);

    // Replace the parent between the two WCC samples. The reply must still
    // describe the directory supplied by the client, now at a different path.
    const auto parent = root + "\\parent", moved = root + "\\moved-parent";
    CHECK(CreateDirectoryA(parent.c_str(), NULL));
    auto child = lookup("parent");
    const auto before = request(1, child, 0);
    blob(child, "child", 5);
    for (int i = 0; i < 6; ++i) word(child, 0);
    competingMkdir = [&] {
        CHECK(MoveFileA(parent.c_str(), moved.c_str()));
        CHECK(CreateDirectoryA(parent.c_str(), NULL));
    };
    const auto replaced = request(9, child, 13);
    competingMkdir = nullptr;
    CHECK(replaced.size() == 120 && get(replaced, 4) == 1 && get(replaced, 32) == 1);
    CHECK(get64(replaced, 16) == get64(before, 72)); // pre-op mtime
    CHECK(get64(replaced, 88) == get64(before, 56)); // post-op fileid
    CHECK(get64(replaced, 88) != GetFileID(parent.c_str()));
    CHECK(RemoveDirectoryA(parent.c_str()) && RemoveDirectoryA(moved.c_str()));
    puts("PASS MKDIR: competing creator, duplicate, success handle and original parent WCC after replacement");
}

static DWORD hardLinkError;
static bool unlinkSourceAfterLink;
BOOL NfsTestCreateHardLink(const char *name, const char *source, LPSECURITY_ATTRIBUTES attrs)
{
    if (hardLinkError) {
        SetLastError(hardLinkError);
        return FALSE;
    }
    const std::string moved = std::string(source) + "-moved";
    CHECK(!MoveFileA(source, moved.c_str()) && GetLastError() == ERROR_SHARING_VIOLATION);
    return CreateHardLinkA(name, source, attrs);
}

void NfsTestAfterHardLink(const char *source)
{
    if (unlinkSourceAfterLink) CHECK(DeleteFileA(source));
}

static void checkHardLink()
{
    save(root + "\\link-source", "DATA", 4);
    const auto source = lookup("link-source");
    auto args = source;
    const auto dest = entry("link-dest");
    args.insert(args.end(), dest.begin(), dest.end());
    const auto linked = request(15, args, 0);
    const auto alias = lookup("link-dest");
    CHECK(get64(request(1, source, 0), 56) == get64(request(1, alias, 0), 56));
    const auto duplicate = request(15, args, 17);
    CHECK(lookup("link-dest") == alias);
    CHECK(linked.size() == 208 && get(linked, 4) == 1 && get(linked, 16) == 2);
    CHECK(get(linked, 92) == 1 && get(linked, 120) == 1);
    CHECK(duplicate.size() == 124 && get(duplicate, 4) == 0 &&
          get(duplicate, 8) == 1 && get(duplicate, 36) == 1);
    request(12, dest, 0);
    for (const auto &failure : {std::pair<DWORD, unsigned>{ERROR_ACCESS_DENIED, 13},
                                {ERROR_NOT_SAME_DEVICE, 18}, {ERROR_DISK_FULL, 28},
                                {ERROR_TOO_MANY_LINKS, 31}, {ERROR_NOT_SUPPORTED, 10004}}) {
        hardLinkError = failure.first;
        CHECK(request(15, args, failure.second).size() == 124);
    }
    hardLinkError = ERROR_SUCCESS;
    request(3, dest, 2);
    // The operation succeeded even if the source name vanished before
    // the server could read the optional post-operation attributes.
    unlinkSourceAfterLink = true;
    const auto unlinked = request(15, args, 0);
    unlinkSourceAfterLink = false;
    CHECK(unlinked.size() == 124 && get(unlinked, 4) == 0);
    CHECK(contents(root + "\\link-dest") == "DATA");
    request(1, source, 70);
    request(12, dest, 0);
    puts("PASS LINK: hard link identity, duplicate, Win32 errors and directory WCC");
}

static void checkRemovalTypes()
{
    const auto file = root + "\\readonly-file", folder = root + "\\ordinary-dir";
    save(file, "KEEP", 4);
    CHECK(SetFileAttributesA(file.c_str(), FILE_ATTRIBUTE_READONLY));
    CHECK(CreateDirectoryA(folder.c_str(), NULL));
    const DWORD fileAttrs = GetFileAttributesA(file.c_str()), dirAttrs = GetFileAttributesA(folder.c_str());
    CHECK(fileAttrs != INVALID_FILE_ATTRIBUTES && (fileAttrs & FILE_ATTRIBUTE_READONLY));
    CHECK(dirAttrs != INVALID_FILE_ATTRIBUTES && (dirAttrs & FILE_ATTRIBUTE_DIRECTORY));

    auto checkWcc = [](const Bytes &reply) {
        CHECK(reply.size() == 120 && get(reply, 4) == 1 && get(reply, 32) == 1);
    };
    checkWcc(request(13, entry("readonly-file"), 20)); // NOTDIR
    CHECK(GetFileAttributesA(file.c_str()) == fileAttrs && contents(file) == "KEEP");
    checkWcc(request(12, entry("ordinary-dir"), 21)); // ISDIR
    CHECK(GetFileAttributesA(folder.c_str()) == dirAttrs);
    const auto held = root + "\\held-file";
    save(held, "KEEP", 4);
    const auto original = lookup("held-file");
    HANDLE blocker = CreateFileA(held.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(blocker != INVALID_HANDLE_VALUE);
    checkWcc(request(12, entry("held-file"), 13)); // ACCES, not a generic I/O error
    CloseHandle(blocker);
    deleteFault = DeleteFault::Denied;
    checkWcc(request(12, entry("held-file"), 13));
    CHECK(contents(held) == "KEEP" && lookup("held-file") == original);
    deleteFault = DeleteFault::Disappeared;
    checkWcc(request(12, entry("held-file"), 2)); // NOENT after the initial type check
    deleteFault = DeleteFault::None;
    CHECK(GetFileAttributesA(held.c_str()) == INVALID_FILE_ATTRIBUTES);
    save(held, "NEXT", 4);
    checkWcc(request(12, entry("held-file"), 0));
    puts("PASS REMOVE: sharing denial, access denial, disappearance and WCC");
    checkWcc(request(12, entry("readonly-file"), 0));
    const auto child = folder + "\\keep";
    save(child, "KEEP", 4);
    CHECK(SetFileAttributesA(folder.c_str(), FILE_ATTRIBUTE_READONLY));
    checkWcc(request(13, entry("ordinary-dir"), 66)); // NOTEMPTY
    const DWORD after = GetFileAttributesA(folder.c_str());
    CHECK(after != INVALID_FILE_ATTRIBUTES && (after & FILE_ATTRIBUTE_READONLY));
    CHECK(contents(child) == "KEEP" && DeleteFileA(child.c_str()));
    checkWcc(request(13, entry("ordinary-dir"), 0));
    CHECK(GetFileAttributesA(file.c_str()) == INVALID_FILE_ATTRIBUTES);
    CHECK(GetFileAttributesA(folder.c_str()) == INVALID_FILE_ATTRIBUTES);
    puts("PASS REMOVE/RMDIR: wrong types preserve attributes and data, WCC and valid removal");
}

static void checkReadRanges()
{
    const std::string path = root + "\\locked";
    save(path, "DATAHOST", 8);
    const Bytes file = lookup("locked");
    HANDLE host = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, 0, NULL);
    CHECK(host != INVALID_HANDLE_VALUE);
    OVERLAPPED range = {};
    range.Offset = 4;
    CHECK(LockFileEx(host, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 4, 0, &range));

    auto read = [&](uint64_t offset, unsigned count, unsigned status) {
        return readRange(file, offset, count, status, 8);
    };
    CHECK(read(4, 4, 5).empty()); // NFS3ERR_IO, no success body
    CHECK(read(0, 8, 5).empty());
    // Reading the unlocked prefix must not probe the next, locked byte for EOF.
    const auto prefix = read(0, 4, 0);
    CHECK(prefix.size() == 16 && get(prefix, 0) == 4 && get(prefix, 4) == 0 &&
          get(prefix, 8) == 4 && !memcmp(prefix.data() + 12, "DATA", 4));
    CHECK(UnlockFileEx(host, 0, 4, 0, &range) && CloseHandle(host));
    const auto tail = read(4, 8, 0);
    CHECK(tail.size() == 16 && get(tail, 0) == 4 && get(tail, 4) == 1 &&
          get(tail, 8) == 4 && !memcmp(tail.data() + 12, "HOST", 4));
    CHECK(get(read(0, 0, 0), 4) == 0 && get(read(8, 0, 0), 4) == 1);
    const auto empty = read(9, 4, 0);
    CHECK(empty.size() == 12 && get(empty, 0) == 0 && get(empty, 4) == 1 && get(empty, 8) == 0);

    // Only the XDR padding should extend this three-byte slice to four bytes.
    const auto slice = read(1, 3, 0);
    CHECK(slice.size() == 16 && get(slice, 0) == 3 && get(slice, 4) == 0 &&
          get(slice, 8) == 3 && !memcmp(slice.data() + 12, "ATA", 3) && slice[15] == 0);

    // A 32-bit seek would wrap to byte 1 and return data instead of EOF.
    const auto beyond = read(0x100000001ULL, 4, 0);
    CHECK(beyond.size() == 12 && get(beyond, 0) == 0 && get(beyond, 4) == 1 && get(beyond, 8) == 0);
    CHECK(read(0x8000000000000000ULL, 4, 22).empty()); // NFS3ERR_INVAL, no success body
    request(12, entry("locked"), 0);

    // One byte beyond the TCP FSINFO maximum must leave EOF clear.
    const unsigned cap = 65536;
    const std::string pattern(cap + 1, 'A');
    save(root + "\\large-read", pattern.data(), pattern.size());
    const auto large = readRange(lookup("large-read"), 0, cap + 1, 0, cap + 1);
    CHECK(large.size() == 12 + cap && get(large, 0) == cap && get(large, 4) == 0);
    CHECK(get(large, 8) == cap && !memcmp(large.data() + 12, pattern.data(), cap));
    request(12, entry("large-read"), 0);
    puts("PASS READ: locked range, adjacent prefix, short read, zero count, EOF, XDR padding, 64-bit offsets and transfer limit");
}

static void checkGuardedSetattr()
{
    const std::string path = root + "\\guarded-times";
    save(path, "DATAHOST", 8);
    const Bytes file = lookup("guarded-times");
    const auto original = request(1, file, 0);
    const unsigned ctime = get(original, 80), ctimeNs = get(original, 84);
    const unsigned when = 1700000000;
    auto setattr = [&](unsigned status, unsigned guardNs, unsigned mtimeNs) {
        Bytes args = file;
        word(args, 0); word(args, 0); word(args, 0); // mode, uid, gid unchanged
        word(args, 1); word(args, 0); word(args, 4); // truncate
        word(args, 2); word(args, when); word(args, 123456700);
        word(args, 2); word(args, when); word(args, mtimeNs);
        word(args, 1); word(args, ctime); word(args, guardNs);
        return request(2, args, status);
    };
    const auto mismatch = setattr(10002, ctimeNs ^ 1, 876543200);
    CHECK(get(mismatch, 4) == 1 && get(mismatch, 24) == ctime && get(mismatch, 28) == ctimeNs);
    CHECK(contents(path) == "DATAHOST");
    CHECK(get(request(1, file, 0), 72) == get(original, 72));
    setattr(22, ctimeNs, 1000000000);
    CHECK(contents(path) == "DATAHOST");
    setattr(0, ctimeNs, 876543200);
    const auto changed = request(1, file, 0);
    CHECK(get(changed, 28) == 4);
    CHECK(get(changed, 64) == when && get(changed, 68) == 123456700);
    CHECK(get(changed, 72) == when && get(changed, 76) == 876543200);
    CHECK(contents(path) == "DATA");

    // Guarded metadata-only SETATTR must exclude cooperating Windows data writers as well.
    HANDLE writer = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, 0, NULL);
    CHECK(writer != INVALID_HANDLE_VALUE);
    const auto held = request(1, file, 0);
    auto setMtime = [&](const Bytes &attrs, unsigned status) {
        Bytes args = file;
        for (int i = 0; i < 5; ++i) word(args, 0); // mode, uid, gid, size and atime unchanged
        word(args, 2); word(args, when + 1); word(args, 200);
        word(args, 1); word(args, get(attrs, 80)); word(args, get(attrs, 84));
        request(2, args, status);
    };
    setMtime(held, 13);
    CHECK(get(request(1, file, 0), 72) == when);
    CHECK(CloseHandle(writer));
    setMtime(request(1, file, 0), 0);
    const auto updated = request(1, file, 0);
    CHECK(get(updated, 72) == when + 1 && get(updated, 76) == 200);
    request(12, entry("guarded-times"), 0);
    puts("PASS SETATTR: ctime guards, invalid nanoseconds, client times with truncate, and host writer exclusion");
}

static void checkDotEntries(const Bytes &dir, const Bytes &parent)
{
    const uint64_t selfID = get64(request(1, dir, 0), 56);
    const uint64_t parentID = get64(request(1, parent, 0), 56);
    CHECK(selfID && parentID);
    for (unsigned proc : {16, 17}) {
        Bytes args = dir;
        for (int i = 0; i < 4; ++i) word(args, 0);
        word(args, 4096);
        if (proc == 17) word(args, 4096);
        const auto reply = request(proc, args, 0);
        size_t pos = 8 + (get(reply, 4) ? 84 : 0) + 8;
        for (unsigned i = 1; i <= 2; ++i) {
            CHECK(get(reply, pos) == 1);
            CHECK(get64(reply, pos + 4) == (i == 1 ? selfID : parentID));
            CHECK(get(reply, pos + 12) == i && pos + 20 <= reply.size());
            CHECK(memcmp(reply.data() + pos + 16, "..", i) == 0);
            CHECK(get64(reply, pos + 20) == i);
            pos += 28;
            if (proc == 17) {
                CHECK(!get(reply, pos) && !get(reply, pos + 4));
                pos += 8;
            }
        }
    }
}

struct DirectoryEntry {
    std::string name;
    uint64_t id, cookie;
    Bytes handle;
};

#ifdef WINNFSD_PROFILE
static thread_local unsigned lastPageBytes;
#endif
struct DirectoryPage {
    uint64_t cookie = 0, verifier = 0;
    std::vector<DirectoryEntry> entries;
    bool eof = false;
};

// Both replies encode the same names and cookies. Only READDIRPLUS adds
// per-entry attributes and handles, and a separate budget for directory data.
static DirectoryPage readPage(unsigned proc, const DirectoryPage &cursor, unsigned count,
                              unsigned maxcount, unsigned status, const Bytes &dir = directory,
                              CNFS3Prog &target = program)
{
    const bool plus = proc == 17;
    Bytes args = dir;
    word64(args, cursor.cookie);
    word64(args, cursor.verifier);
    word(args, count);
    if (plus) word(args, maxcount);
    const auto reply = request(proc, args, status, target);
    CHECK(get(reply, 4) <= 1);
    size_t pos = 8 + (get(reply, 4) ? 84 : 0);
    if (status) {
        CHECK(pos == reply.size()); // Only status and post_op_attr, no partial page.
        return {};
    }
    const unsigned limit = plus ? maxcount : count;
    if (reply.size() - 4 > limit)
        fprintf(stderr, "procedure %u body %zu > limit %u\n", proc, reply.size() - 4, limit);
    CHECK(reply.size() - 4 <= limit);
#ifdef WINNFSD_PROFILE
    lastPageBytes = static_cast<unsigned>(reply.size() - 4);
#endif
    DirectoryPage page;
    page.verifier = get64(reply, pos);
    pos += 8;
    if (cursor.cookie) CHECK(page.verifier == cursor.verifier);
    size_t used = 0;
    page.cookie = cursor.cookie;
    while (get(reply, pos)) {
        const auto start = pos;
        page.entries.emplace_back();
        auto &item = page.entries.back();
        item.id = get64(reply, pos + 4);
        const auto length = get(reply, pos + 12);
        pos += 16;
        CHECK(length <= reply.size() - pos);
        item.name.assign(reply.begin() + pos, reply.begin() + pos + length);
        pos += (length + 3) & ~3u;
        item.cookie = get64(reply, pos);
        CHECK(item.cookie > page.cookie);
        page.cookie = item.cookie;
        pos += 8;
        if (!plus) continue;
        used += pos - start;
        if (used > count)
            fprintf(stderr, "READDIRPLUS directory bytes %zu > dircount %u\n", used, count);
        CHECK(used <= count);
        if (get(reply, pos)) {
            CHECK(get64(reply, pos + 56) == item.id);
            pos += 84;
        }
        pos += 4;
        const auto hasHandle = get(reply, pos);
        pos += 4;
        if (hasHandle) {
            CHECK(get(reply, pos) == NFS3_FHSIZE && pos + 4 + NFS3_FHSIZE <= reply.size());
            item.handle.assign(reply.begin() + pos, reply.begin() + pos + 4 + NFS3_FHSIZE);
            pos += 4 + NFS3_FHSIZE;
        }
    }
    page.eof = get(reply, pos + 4) != 0;
    CHECK(pos + 8 == reply.size());
    return page;
}

static DirectoryPage readPlus(const DirectoryPage &cursor, unsigned dircount, unsigned maxcount,
                              unsigned status = 0)
{
    return readPage(17, cursor, dircount, maxcount, status);
}

static void checkIndependentListings()
{
    const auto path = root + "\\independent";
    CHECK(CreateDirectoryA(path.c_str(), NULL));
    const auto child = lookup("independent");
    HANDLE started = CreateEvent(NULL, TRUE, FALSE, NULL);
    HANDLE resume = CreateEvent(NULL, TRUE, FALSE, NULL);
    CHECK(started && resume);
    bool concurrent = false;
    std::thread listing([&] {
        beforeScan = [&] {
            if (directoryScans) return;
            SetEvent(started);
            concurrent = WaitForSingleObject(resume, 5000) == WAIT_OBJECT_0;
        };
        const auto page = readPage(16, {}, 4096, 0, 0, child);
        CHECK(page.eof && page.entries.size() == 2);
    });
    const bool waiting = WaitForSingleObject(started, 5000) == WAIT_OBJECT_0;
    if (waiting) CHECK(!readPlus({}, 4096, 4096).entries.empty());
    SetEvent(resume);
    listing.join();
    CloseHandle(started);
    CloseHandle(resume);
    request(13, entry("independent"), 0);
    CHECK(waiting && concurrent);
    puts("PASS READDIRPLUS on another directory during a paused READDIR scan");
}

// Pause the first scan until the second request either joins it or starts
// a duplicate scan. Both paths release the first thread without a sleep.
static void checkConcurrentScan(const std::function<void(unsigned, CNFS3Prog &)> &run,
                                unsigned expected)
{
    CNFS3Prog cold;
    cold.SetLogOn(false);
    HANDLE started = CreateEvent(NULL, TRUE, FALSE, NULL);
    HANDLE joined = CreateEvent(NULL, TRUE, FALSE, NULL);
    CHECK(started && joined);
    unsigned scans[2] = {};
    std::thread first([&] {
        beforeScan = [&] {
            if (directoryScans) return;
            SetEvent(started);
            CHECK(WaitForSingleObject(joined, 5000) == WAIT_OBJECT_0);
        };
        run(16, cold);
        scans[0] = directoryScans;
    });
    CHECK(WaitForSingleObject(started, 5000) == WAIT_OBJECT_0);
    std::thread second([&] {
        joinedScan = joined;
        beforeScan = [&] { if (!directoryScans) SetEvent(joined); };
        run(17, cold);
        scans[1] = directoryScans;
    });
    first.join();
    second.join();
    CloseHandle(started);
    CloseHandle(joined);
    printf("Concurrent READDIR/PLUS: %u + %u native entries, expected %u\n", scans[0], scans[1], expected);
    CHECK(scans[0] + scans[1] == expected);
}

static void checkLateReaders()
{
    // Distinct directories prevent a later reader from borrowing another's
    // lookahead. On the simulated slow disk each prefix needs two requests.
    constexpr unsigned readers = 9, files = 2050;
    Bytes dirs[readers];
    DirectoryPage cursors[readers], tails[readers];
    auto path = [](unsigned i) { return root + "\\late-" + std::to_string(i); };
    for (unsigned i = 0; i < readers; ++i) {
        CHECK(CreateDirectoryA(path(i).c_str(), NULL));
        for (unsigned j = 0; j < files; ++j) save(path(i) + "\\" + std::to_string(j), "", 0);
        dirs[i] = handle(path(i));
        const auto first = readPage(16, {}, 4096, 0, 0, dirs[i]);
        cursors[i] = {2048, first.verifier};
        tails[i] = readPage(16, cursors[i], 4096, 0, 0, dirs[i]);
        CHECK(tails[i].eof && tails[i].entries.size() == files + 2 - 2048);
    }

    CNFS3Prog cold;
    cold.SetLogOn(false);
    slowDirectory = true;
    directoryScans = 0;
    unsigned retries = 0;
    auto retry = [&](unsigned i, CNFS3Prog &server) {
        readPage(16, cursors[i], 4096, 0, 10008, dirs[i], server);
        ++retries;
    };
    auto finish = [&](unsigned i) {
        auto page = readPage(17, cursors[i], 4096, 4096, 0, dirs[i], cold);
        CHECK(page.eof && page.entries.size() == tails[i].entries.size());
        for (size_t j = 0; j < page.entries.size(); ++j) {
            CHECK(page.entries[j].name == tails[i].entries[j].name);
            CHECK(page.entries[j].cookie == 2049 + j);
        }
    };
    for (unsigned i = 0; i < readers; ++i) retry(i, cold);
    CHECK(directoryScans == 8 * 1024);
    for (unsigned i = 0; i < 8; ++i) finish(i);
    retry(8, cold);
    finish(8);
    CHECK(directoryScans == readers * (files + 2));
    printf("PASS READDIR/PLUS: %u late readers, %u JUKEBOX, %u native entries\n",
           readers, retries, directoryScans);
    {
        CNFS3Prog abandoned;
        abandoned.SetLogOn(false);
        for (unsigned i = 0; i < 7; ++i) retry(i, abandoned);
        // The eighth scan is still in flight when the ninth arrives.
        const auto before = directoryScans;
        bool overlapped = false;
        beforeScan = [&] {
            if (directoryScans != before) return;
            std::thread ninth([&] {
                retry(8, abandoned);
                CHECK(directoryScans == 0);
            });
            CHECK(WaitForSingleObject(ninth.native_handle(), 5000) == WAIT_OBJECT_0);
            ninth.join();
            overlapped = true;
        };
        retry(7, abandoned);
        beforeScan = {};
        CHECK(overlapped && directoryScans == before + 1024);
        // A restart can cache names without evicting any of the eight searches.
        auto first = readPage(16, {}, 4096, 0, 0, dirs[0], abandoned);
        readPage(17, first, 4096, 4096, 0, dirs[0], abandoned);
        retry(8, abandoned);
        CHECK(directoryScans == before + 2048);
        // Absent clients cannot reserve all searches indefinitely.
        directoryTicks += 30000;
        retry(8, abandoned);
        CHECK(directoryScans == before + 3072);
        CHECK(readPage(17, cursors[8], 4096, 4096, 0, dirs[8], abandoned).eof);
    }
    slowDirectory = false;
    for (unsigned i = 0; i < readers; ++i) {
        for (unsigned j = 0; j < files; ++j)
            CHECK(DeleteFileA((path(i) + "\\" + std::to_string(j)).c_str()));
        CHECK(RemoveDirectoryA(path(i).c_str()));
    }
}

// A redirector can still report the directory timestamps from LOOKUP on
// the first attributes-only open after populating a new directory.
static void checkUncFirstPage()
{
    for (unsigned proc : {16u, 17u}) {
        const auto name = "listing-" + std::to_string(proc);
        const auto path = root + "\\" + name;
        CHECK(CreateDirectoryA(path.c_str(), nullptr));
        const auto dir = lookup(name.c_str());
        const auto child = path + "\\child";
        save(child, "X", 1);
        const auto page = readPage(proc, {}, 4096, 4096, 0, dir);
        CHECK(page.eof);
        const auto id = GetFileID(child.c_str());
        unsigned seen = 0;
        for (const auto &item : page.entries) {
            if (item.name == "." || item.name == "..") continue;
            CHECK(item.name == "child" && id && item.id == id);
            if (proc == 17) CHECK(!item.handle.empty());
            ++seen;
        }
        CHECK(seen == 1);
        CHECK(DeleteFileA(child.c_str()));
        request(13, entry(name.c_str()), 0);
    }
    puts("PASS UNC READDIR and READDIRPLUS after populating a newly looked-up directory");
}

static void checkDirectoryIds()
{
    const auto path = root + "\\ids";
    CHECK(CreateDirectoryA(path.c_str(), nullptr));
    const auto dir = lookup("ids");
    const auto file = path + "\\file", alias = path + "\\alias";
    save(file, "X", 1);
    CHECK(CreateHardLinkA(alias.c_str(), file.c_str(), nullptr));
    const auto id = GetFileID(file.c_str());
    CHECK(id && id == GetFileID(alias.c_str()));
    for (bool fallback : {false, true}) {
        legacySearch = fallback;
        batchedIds = 0;
        const auto page = readPage(16, {}, 4096, 0, 0, dir);
        CHECK(page.eof && page.entries.size() == 4);
        for (const auto &item : page.entries)
            if (item.name != "." && item.name != "..") CHECK(item.id == id);
        CHECK(batchedIds == (fallback ? 0u : 2u));
    }
    legacySearch = false;
    CHECK(DeleteFileA(file.c_str()) && DeleteFileA(alias.c_str()));
    request(13, entry("ids"), 0);
    puts("PASS READDIR: batch and fallback preserve hard-link IDs");
}

static void checkDirectoryWindows()
{
    const std::string path = root + "\\window-pages";
    CHECK(CreateDirectoryA(path.c_str(), NULL));
    std::vector<std::string> expected;
    for (unsigned i = 0; i < 3300; ++i) {
        expected.push_back("entry-" + std::to_string(i));
        save(path + "\\" + expected.back(), "", 0);
    }

    const auto dir = lookup("window-pages");
    checkDotEntries(directory, directory);
    checkDotEntries(dir, directory);
    auto page = [&](const DirectoryPage &cursor, unsigned status = 0) {
        // Spread the last window across several replies.
        return readPage(16, cursor, 1024, 0, status, dir);
    };
    directoryScans = 0;
    DirectoryPage cursor, saved;
    std::vector<std::string> listing;
    while (!cursor.eof) {
        cursor = page(cursor);
        CHECK(!cursor.entries.empty());
        for (const auto &item : cursor.entries) {
            CHECK(item.cookie == listing.size() + 1);
            if (item.name != "." && item.name != "..")
                CHECK(item.id == GetFileID((path + "\\" + item.name).c_str()));
            listing.push_back(item.name);
        }
        CHECK(listing.size() <= expected.size() + 2);
        if (!saved.cookie && cursor.cookie > 3072 && !cursor.eof) saved = cursor;
    }
    CHECK(saved.cookie > 3072 && saved.cookie < cursor.cookie);
    CHECK(listing.size() == expected.size() + 2 && listing[0] == "." && listing[1] == "..");
    const unsigned work = directoryScans;
    CHECK(work == cursor.cookie); // One native scan per returned name, including dot entries.
    page({5, cursor.verifier}); // Previous windows remain usable for a retried request.
    CHECK(directoryScans == work);

    // Busy short listings used to evict the expensive late window.
    std::vector<std::string> siblings;
    for (unsigned i = 0; i < 8; ++i) {
        siblings.push_back("evict-" + std::to_string(i));
        const auto &name = siblings.back();
        CHECK(CreateDirectoryA((root + "\\" + name).c_str(), NULL));
        const auto other = readPage(16, {}, 4096, 0, 0, lookup(name.c_str()));
        CHECK(other.eof && other.entries.size() == 2);
    }
    auto checkTail = [&](unsigned proc, CNFS3Prog &target) {
        auto next = saved;
        size_t index = static_cast<size_t>(saved.cookie);
        while (!next.eof) {
            next = readPage(proc, next, 1024, 4096, 0, dir, target);
            CHECK(!next.entries.empty());
            if (slowDirectory) CHECK(next.entries.size() <= 16 && (next.eof || next.entries.size() == 16));
            for (const auto &item : next.entries) {
                CHECK(index < listing.size() && item.name == listing[index]);
                CHECK(item.cookie == index + 1);
                ++index;
            }
        }
        CHECK(index == listing.size());
    };
    const unsigned beforeResume = directoryScans;
    checkTail(16, program);
    checkTail(17, program);
    slowDirectory = true;
    checkTail(16, program);
    checkTail(17, program);
    slowDirectory = false;
    puts("PASS READDIR/PLUS: slow metadata yields partial pages with continuous cookies");
    CHECK(directoryScans == beforeResume);
    checkConcurrentScan(checkTail, work);
    checkConcurrentScan([&](unsigned proc, CNFS3Prog &target) {
        if (proc == 16) {
            // Enough for the fixed fields, but not even one entry. This
            // caller must not prevent the waiting PLUS reply from publishing.
            readPage(16, saved, 20, 0, 10005, dir, target);
        } else {
            checkTail(17, target);
            checkTail(16, target);
        }
    }, work);
    checkConcurrentScan([&](unsigned proc, CNFS3Prog &target) {
        readPage(proc, {cursor.cookie + 1024, cursor.verifier}, 1024, 4096, 10003, dir, target);
    }, work);
    checkConcurrentScan([&](unsigned proc, CNFS3Prog &target) {
        const auto first = readPage(proc, {}, 1024, 4096, 0, dir, target);
        CHECK(!first.entries.empty() && first.entries.front().name == "." && !first.eof);
    }, 1024);
    CNFS3Prog cold;
    cold.SetLogOn(false);
    checkTail(17, cold);
    CHECK(directoryScans == beforeResume + work); // One cold reconstruction.
    checkTail(16, cold);
    CHECK(directoryScans == beforeResume + work);
    for (const auto &name : siblings) request(13, entry(name.c_str()), 0);
    puts("PASS READDIR/PLUS: late cookie survives eight sibling listings, cold replay scans once");

    // A slow prefix scan returns a retryable status without a partial page.
    // The other procedure must resume the same search instead of starting over.
    CNFS3Prog slow;
    slow.SetLogOn(false);
    const auto beforeSlow = directoryScans;
    slowDirectory = true;
    readPage(16, saved, 1024, 4096, 10008, dir, slow);
    CHECK(directoryScans == beforeSlow + 1024);
    readPage(17, saved, 1024, 4096, 10008, dir, slow);
    CHECK(directoryScans == beforeSlow + 2048);
    // A second client restarts the listing while the first waits to retry.
    const auto other = readPage(16, {}, 1024, 4096, 0, dir, slow);
    CHECK(!other.entries.empty() && other.entries.front().name == "." && !other.eof);
    // A short request for a different window cannot consume the saved search.
    readPage(16, {2048, other.verifier}, 20, 0, 10005, dir, slow);
    const auto beforeRetry = directoryScans;
    checkTail(17, slow);
    slowDirectory = false;
    CHECK(directoryScans - beforeRetry == work - 2048);
    puts("PASS READDIR/PLUS: JUKEBOX retry retains progress across a second listing");

    listing.erase(listing.begin(), listing.begin() + 2);
    std::sort(expected.begin(), expected.end());
    std::sort(listing.begin(), listing.end());
    CHECK(listing == expected);
    const unsigned beforeRestart = directoryScans;
    const auto restart = page({});
    const unsigned restartWork = directoryScans;
    CHECK(restartWork == beforeRestart + 1024);
    page({cursor.cookie, restart.verifier});
    const unsigned tailWork = directoryScans;
    CHECK(tailWork - restartWork == work - 1024); // Skip a window using the live lookahead.
    page({cursor.cookie + 1024, restart.verifier}, 10003); // Known EOF outside the cached window.
    CHECK(directoryScans == tailWork);
    // A change during prefix reconstruction wins over a retryable response.
    CNFS3Prog changed;
    changed.SetLogOn(false);
    slowDirectory = true;
    beforeScan = [&] {
        if (directoryScans == tailWork) save(path + "\\new", "", 0);
    };
    readPage(17, saved, 1024, 4096, 10003, dir, changed);
    beforeScan = {};
    slowDirectory = false;
    CHECK(directoryScans == tailWork + 1024);
    page({5, restart.verifier}, 10003);
    CHECK(DeleteFileA((path + "\\new").c_str()));
    for (const auto &name : expected) CHECK(DeleteFileA((path + "\\" + name).c_str()));
    request(13, entry("window-pages"), 0);
    printf("PASS READDIR: %u native entries scanned for %zu files across windows\n", work, expected.size());
}

static void checkRenameDuringScan()
{
    const auto parent = directory;
    for (unsigned proc : {16, 17}) {
        const auto name = "scan-" + std::to_string(proc);
        const auto path = root + "\\" + name;
        CHECK(CreateDirectoryA(path.c_str(), NULL));
        directory = lookup(name.c_str());
        save(path + "\\old", "A", 1);
        save(path + "\\sibling", "B", 1);
        // Backdate the directory so even a coarse clock observes the rename.
        setModificationTime(path, 1600000000, 0);
        const auto before = get64(request(1, directory, 0), 72);

        directoryScans = 0;
        renameOnScan = path;
        readPage(proc, {}, 4096, 4096, 10003); // NFS3ERR_BAD_COOKIE
        CHECK(renameOnScan.empty());
        CHECK(get64(request(1, directory, 0), 72) != before);

        const auto fresh = readPage(proc, {}, 4096, 4096, 0);
        CHECK(fresh.eof);
        std::vector<std::string> names;
        for (const auto &item : fresh.entries) names.push_back(item.name);
        std::sort(names.begin(), names.end());
        const std::vector<std::string> expected = {".", "..", "new", "sibling"};
        CHECK(names == expected);

        request(12, entry("new"), 0);
        request(12, entry("sibling"), 0);
        directory = parent;
        request(13, entry(name.c_str()), 0);
        printf("PASS %s: mid-scan rename, BAD_COOKIE without a partial page and clean restart\n",
               proc == 17 ? "READDIRPLUS" : "READDIR");
    }
}

static void checkPlusPagination()
{
    const auto parent = directory;
    const auto path = root + "\\pages";
    CHECK(CreateDirectoryA(path.c_str(), NULL));
    directory = lookup("pages");
    save(path + "\\one", "OLD", 3);
    save(path + "\\two", "TWO", 3);
    // Ensure the later rename changes the reported time even on a coarse clock.
    setModificationTime(path, 1600000000, 0);

    const auto dot = readPlus({}, 32, 4096);
    CHECK(dot.entries.size() == 1 && dot.entries[0].name == ".");
    CHECK(!dot.eof);
    const auto dots = readPlus(dot, 28, 4096);
    CHECK(dots.entries.size() == 1 && dots.entries[0].name == ".." && !dots.eof);

    // A failed request must not consume the next name. 104 bytes for the
    // envelope with directory attributes, 28 for the name record, 8 for flags.
    readPlus(dots, 27, 4096, 10005); // NFS3ERR_TOOSMALL
    // Omit optional attributes and handles. The padded name still costs
    // 28 bytes, plus 20 fixed bytes and two 4-byte presence flags.
    readPlus(dots, 28, 55, 10005);
    batchedIds = pathResolutions = 0;
    const auto minimal = readPlus(dots, 28, 56);
    CHECK(minimal.entries.size() == 1 && minimal.entries.front().handle.empty());
    CHECK(batchedIds == 1 && pathResolutions == 2);
    const auto slim = readPlus(dots, 28, 140 + NFS3_FHSIZE);
    CHECK(slim.entries.size() == 1 && !slim.eof);
    CHECK(minimal.cookie == slim.cookie && minimal.entries.front().name == slim.entries.front().name);
    // A failure on the final directory check must discard the assembled reply.
    failResolution = 3;
    readPlus(dots, 28, 140 + 4 + NFS3_FHSIZE, 5);
    CHECK(!failResolution);
    batchedIds = pathResolutions = 0;
    const auto full = readPlus(dots, 28, 140 + 4 + NFS3_FHSIZE);
    CHECK(batchedIds == 0 && pathResolutions == 3); // Directory, child, directory.
    CHECK(full.entries.size() == 1 && !full.eof && full.cookie == slim.cookie);
    const auto &first = full.entries[0];
    CHECK(first.name == slim.entries[0].name && first.id == slim.entries[0].id);
    CHECK(first.id == minimal.entries[0].id);
    CHECK(first.handle == lookup(first.name.c_str()));
    const auto tail = readPlus(full, 28, 4096);
    CHECK(tail.eof && tail.entries.size() == 1);
    const auto &last = tail.entries[0];
    CHECK((first.name == "one" && last.name == "two") || (first.name == "two" && last.name == "one"));
    const auto end = readPlus(tail, 0, 20);
    CHECK(end.eof && end.entries.empty());
    puts("PASS pagination: READDIRPLUS byte limits, retry, continuation and EOF");

    // A rename invalidates the cursor, but the object and its sibling live on.
    renameEntry(first.name.c_str(), "new", 0);
    readPlus(full, 4096, 4096, 10003); // NFS3ERR_BAD_COOKIE
    const auto fresh = readPlus({}, 4096, 4096);
    CHECK(fresh.eof && fresh.entries.size() == 4 && fresh.verifier != full.verifier);
    unsigned found = 0;
    for (const auto &item : fresh.entries) {
        if (item.name == "new") {
            CHECK(item.id == first.id && item.handle == first.handle);
            found |= 1;
        } else if (item.name == last.name) {
            CHECK(item.id == last.id && item.handle == last.handle);
            found |= 2;
        } else CHECK(item.name == "." || item.name == "..");
    }
    CHECK(found == 3);
    request(3, entry(first.name.c_str()), 2); // NFS3ERR_NOENT
    CHECK(get64(request(1, first.handle, 0), 56) == first.id);

    // Reusing the name must not let an old handle address its replacement.
    request(12, entry("new"), 0);
    request(1, first.handle, 70); // NFS3ERR_STALE
    create("new", 1, 0);
    request(1, first.handle, 70);
    const auto replacement = lookup("new");
    CHECK(get(replacement, 4) == get(first.handle, 4)); // Reused slot.
    CHECK(memcmp(replacement.data() + 4 + NFS_GENERATION_OFFSET,
                 first.handle.data() + 4 + NFS_GENERATION_OFFSET, sizeof(uint64_t)) != 0);
    request(1, replacement, 0);
    writeData(replacement, 2, 0);
    CHECK(contents(path + "\\new") == "DATA" && lookup(last.name.c_str()) == last.handle);
    request(12, entry("new"), 0);
    request(12, entry(last.name.c_str()), 0);
    directory = parent;
    request(13, entry("pages"), 0);
    puts("PASS READDIRPLUS after RENAME, stale handle after REMOVE and name reuse");
}

static void checkFileImage(const Bytes &file, const std::string &path, const std::string &expected)
{
    CHECK(contents(path) == expected);
    CHECK(get64(request(1, file, 0), 24) == expected.size());
    const auto data = readRange(file, 0, 128, 0, expected.size());
    CHECK(data.size() == 12 + ((expected.size() + 3) & ~size_t(3)));
    CHECK(get(data, 0) == expected.size() && get(data, 4) == 1);
    CHECK(get(data, 8) == expected.size() && !memcmp(data.data() + 12, expected.data(), expected.size()));
}

static void checkWriteBoundaries()
{
    const std::string path = root + "\\write-bounds";
    save(path, "abcdefgh", 8);
    const auto file = lookup("write-bounds");

    // A zero-byte WRITE beyond EOF must preserve both size and data.
    const auto verifier = commit(file, 0);
    CHECK(writeData(file, 2, 0, 0, 12, "DATA", 0, 0) == verifier);
    checkFileImage(file, path, "abcdefgh");

    auto writeAt = [&](uint64_t offset, const char *data, unsigned count, unsigned status) {
        return writeRequest(file, 2, status, count, offset, data, count);
    };
    writeAt(1ULL << 63, "NEXT", 4, 22); // NFS3ERR_INVAL
    checkFileImage(file, path, "abcdefgh");

    // An overwrite ends at byte 4 but the file is still eight bytes long.
    const auto overwrite = writeAt(2, "XY", 2, 0);
    CHECK(get(overwrite, 4) == 1 && get64(overwrite, 8) == 8);
    CHECK(get(overwrite, 32) == 1 && get64(overwrite, 56) == 8);
    checkFileImage(file, path, "abXYefgh");

    // A failed flush can still leave a short write visible in both WCC and the file.
    fault = ShortWriteFlushError;
    const auto wcc = writeAt(8, "NEXT", 4, 5); // NFS3ERR_IO
    fault = None;
    CHECK(contents(path) == "abXYefghNEX");
    CHECK(wcc.size() == 120 && get(wcc, 4) == 1 && get64(wcc, 8) == 8);
    CHECK(get(wcc, 32) == 1 && get64(wcc, 56) == 11);

    writeAt(13, "XY", 2, 0);
    CHECK(contents(path) == std::string("abXYefghNEX\0\0XY", 15));
    request(12, entry("write-bounds"), 0);
    puts("PASS WRITE: zero count, 64-bit offset, overwrite, failed flush and gap after EOF");
}

static void checkLargeWrites()
{
    const std::string path = root + "\\large-write";
    save(path, "HEADKEEP", 8);
    HANDLE host = CreateFileA(path.c_str(), GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(host != INVALID_HANDLE_VALUE);
    DWORD returned = 0;
    BOOL sparse = DeviceIoControl(host, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &returned, NULL);
    DWORD error = sparse ? ERROR_SUCCESS : GetLastError();
    CHECK(CloseHandle(host));
    if (error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED) {
        CHECK(DeleteFileA(path.c_str()));
        printf("SKIP large WRITE: sparse files unavailable (Windows %lu)\n", error);
        return;
    }
    CHECK(sparse);
    DWORD attributes = GetFileAttributesA(path.c_str());
    CHECK(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_SPARSE_FILE));

    const auto file = lookup("large-write");
    const auto verifier = commit(file, 0);
    constexpr uint64_t boundary = 1ULL << 32;
    auto checkRead = [&](uint64_t offset, const char *expected, unsigned length, uint64_t size) {
        const auto data = readRange(file, offset, length, 0, size);
        CHECK(get(data, 0) == length && get(data, 4) == (offset + length == size));
        CHECK(get(data, 8) == length && data.size() >= 12 + length);
        CHECK(!memcmp(data.data() + 12, expected, length));
    };

    // The first WRITE starts below 4 GiB but its end needs a 64-bit size.
    CHECK(writeData(file, 2, 0, 4, boundary - 2, "ABCD") == verifier);
    CHECK(get64(request(1, file, 0), 24) == boundary + 2);
    checkRead(boundary - 2, "ABCD", 4, boundary + 2);

    // Losing the high word would overwrite KEEP at offset 4.
    CHECK(writeData(file, 2, 0, 4, boundary + 4, "WXYZ") == verifier);
    CHECK(get64(request(1, file, 0), 24) == boundary + 8);
    checkRead(0, "HEADKEEP", 8, boundary + 8);
    checkRead(boundary + 4, "WXYZ", 4, boundary + 8);
    checkRead(boundary - 2, "ABCD\0\0WXYZ", 10, boundary + 8);
    request(12, entry("large-write"), 0);
    puts("PASS sparse WRITE across and above 4 GiB, GETATTR, READ and low-offset sentinel");
}

static void checkOverlappingWrites(bool nfsLast)
{
    const auto path = root + "\\overlap";
    save(path, "0------7", 8);
    const auto file = lookup("overlap");
    const auto verifier = commit(file, 0);
    const unsigned before = flushes;
    auto write = [&](bool nfs) {
        if (nfs) {
            CHECK(writeData(file, 2, 0, 4, 1, "ABCD") == verifier);
            return;
        }
        HANDLE host = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  NULL, OPEN_EXISTING, 0, NULL);
        CHECK(host != INVALID_HANDLE_VALUE);
        CHECK(SetFilePointer(host, 3, NULL, FILE_BEGIN) == 3);
        if (beforeWrite) beforeWrite();
        DWORD written = 0;
        CHECK(WriteFile(host, "wxyz", 4, &written, NULL) && written == 4);
        CHECK(FlushFileBuffers(host) && CloseHandle(host));
    };

    HANDLE ready = CreateEvent(NULL, FALSE, FALSE, NULL);
    HANDLE resume = CreateEvent(NULL, FALSE, FALSE, NULL);
    CHECK(ready && resume);
    std::thread delayed([&] {
        beforeWrite = [&] {
            CHECK(SetEvent(ready));
            CHECK(WaitForSingleObject(resume, 10000) == WAIT_OBJECT_0);
        };
        write(nfsLast);
    });
    CHECK(WaitForSingleObject(ready, 10000) == WAIT_OBJECT_0);
    write(!nfsLast);
    CHECK(contents(path) == (nfsLast ? "0--wxyz7" : "0ABCD--7"));
    CHECK(SetEvent(resume));
    delayed.join();
    CHECK(CloseHandle(ready) && CloseHandle(resume));

    // Only bytes 3 and 4 belong to both writers. Keep both outer sentinels.
    const char *expected = nfsLast ? "0ABCDyz7" : "0ABwxyz7";
    CHECK(flushes == before + 1);
    checkFileImage(file, path, expected);
    request(12, entry("overlap"), 0);
    printf("PASS overlapping WRITE: %s last, counts, size and intact adjacent bytes\n",
           nfsLast ? "NFS" : "Windows");
}

static void checkSharedWrites()
{
    const std::string path = root + "\\shared";
    save(path, "----HOST", 8);
    const Bytes file = lookup("shared");
    HANDLE host = CreateFileA(path.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(host != INVALID_HANDLE_VALUE);
    const auto opened = create("shared", 0, 0);
    CHECK(get(opened, 4) == 1 && opened.size() >= 8 + file.size() &&
          !memcmp(opened.data() + 8, file.data(), file.size()));
    create("shared", 0, 13, 0, true); // explicit truncation still requires exclusive write access
    CHECK(contents(path) == "----HOST");
    const unsigned before = flushes;
    const auto verifier = writeData(file, 2, 0);
    CHECK(flushes == before + 1 && commit(file, 0) == verifier);
    request(1, file, 0); // GETATTR while Windows still has the file open
    Bytes read = file;
    word(read, 0); word(read, 0); word(read, 8);
    const auto reply = request(6, read, 0);
    const size_t pos = 8 + (get(reply, 4) ? 84 : 0);
    CHECK(get(reply, pos) == 8 && get(reply, pos + 8) == 8);
    CHECK(reply.size() == pos + 20 && !memcmp(reply.data() + pos + 12, "DATAHOST", 8));
    CHECK(CloseHandle(host));

    fault = OpenHostWriter;
    const auto wcc = writeRequest(file, 0, 0, 4, 2, "NEXT", 4);
    fault = None;
    CHECK(wcc.size() == 136 && writeVerifier(wcc, 4) == verifier);
    CHECK(get(wcc, 4) == 1 && get64(wcc, 8) == 8);
    CHECK(get(wcc, 32) == 1 && get64(wcc, 56) == 12);
    checkFileImage(file, path, "DANEXTSTTAIL");
    puts("PASS shared WRITE: Windows extension, WCC 8 to 12, GETATTR and READ");

    // A real sharing denial must still reach the client without changing data.
    save(path, "KEEP", 4);
    host = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(host != INVALID_HANDLE_VALUE);
    const unsigned completed = flushes;
    create("shared", 0, 13);
    writeData(file, 2, 13);
    CHECK(flushes == completed && CloseHandle(host));
    CHECK(contents(path) == "KEEP");
    CHECK(writeData(file, 2, 0) == verifier && contents(path) == "DATA");
    request(12, entry("shared"), 0);
    puts("PASS shared WRITE in both open orders, UNCHECKED CREATE, READ, GETATTR and explicit write denial");
}

static void checkLink(const Bytes &link, const std::string &name)
{
    CHECK(lookup("symbolic") == link);
    CHECK(get(request(1, link, 0), 4) == 5); // NF3LNK
    Bytes access = link;
    word(access, 0xffffffffu);
    CHECK(get(request(4, access, 0), 92) == 1);
    const auto reply = request(5, link, 0);
    size_t pos = 8 + (get(reply, 4) ? 84 : 0);
    CHECK(get(reply, pos) == name.size() && reply.size() >= pos + 4 + name.size());
    CHECK(memcmp(reply.data() + pos + 4, name.data(), name.size()) == 0);
    Bytes range = link;
    word64(range, 0); word(range, 1);
    CHECK(request(6, range, 22).size() == 92);
    word(range, 2); blob(range, "x", 1);
    CHECK(request(7, range, 22).size() == 12);
}

static void checkSymlink(const std::string &name)
{
    const auto path = root + "\\symbolic", target = root + "\\" + name, moved = root + "\\moved";
    auto args = entry("symbolic");
    for (int i = 0; i < 6; ++i) word(args, 0); // unset sattr3
    blob(args, name.data(), static_cast<unsigned>(name.size()));
    const auto created = request(10, args, 0);
    CHECK(get(created, 4) == 1 && get(created, 8) == NFS3_FHSIZE);
    CHECK(created.size() == 280 && get(created, 164) == 1 && get(created, 192) == 1);
    const auto duplicate = request(10, args, 17);
    CHECK(duplicate.size() == 120 && get(duplicate, 4) == 1 && get(duplicate, 32) == 1);
    const auto link = lookup("symbolic");
    CHECK(created.size() >= 8 + link.size() && memcmp(created.data() + 8, link.data(), link.size()) == 0);
    checkLink(link, name); // dangling
    failResolution = 2; // The reparse point opens, but its target validation fails.
    CHECK(request(1, link, 5).size() == 4 && !failResolution);
    CHECK(get(request(1, link, 0), 4) == 5);
    for (auto failure : {ReparseFault::Failed, ReparseFault::Short}) {
        reparseFault = failure;
        const auto failed = request(5, link, 5);
        CHECK(failed.size() == 92 && get(failed, 4) == 1 && get(failed, 8) == 5);
    }
    reparseFault = ReparseFault::None;
    puts("PASS READLINK: failed and short reparse reads return IO with link attributes");
    save(target, "FIRST", 5);
    checkLink(link, name);
    CHECK(MoveFileA(target.c_str(), moved.c_str()));
    save(target, "SECOND", 6);
    checkLink(link, name);
    Bytes truncate = link;
    for (unsigned v : {0, 0, 0, 1, 0, 0, 0, 0, 0}) word(truncate, v);
    request(2, truncate, 22);
    CHECK(contents(target) == "SECOND" && contents(moved) == "FIRST");
    CHECK(DeleteFileA(target.c_str()) && DeleteFileA(moved.c_str()));
    checkLink(link, name);
    request(12, entry("symbolic"), 0);
    CHECK(GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES);
    puts("PASS symlink identity, dangling LOOKUP/READLINK, target replacement, SETATTR and REMOVE");
}

static void checkCp932Pagination()
{
    // RFC 1813 section 3.3.17. Each name ends with the two bytes of U+8868.
    // The directory record uses 24 fixed bytes plus the padded byte string.
    const struct { const char *name; unsigned dircount; } cases[] = {
        {"a\x95\x5c", 28}, {"ab\x95\x5c", 28}, {"abc\x95\x5c", 32}
    };
    for (const auto &test : cases) {
        create(test.name, 2, 0);
        const auto found = request(3, entry(test.name), 0);
        CHECK(get(found, 4) == NFS3_FHSIZE);
        const size_t attrs = 8 + NFS3_FHSIZE;
        CHECK(get(found, attrs) == 1);
        const auto id = get64(found, attrs + 56);

        const auto dots = readPlus({}, 56, 4096);
        CHECK(!dots.eof && dots.entries.size() == 2);
        CHECK(dots.entries[0].name == "." && dots.entries[1].name == "..");
        // 104 bytes for the envelope, 8 for optional flags, 68 for the handle.
        const unsigned maxcount = 104 + test.dircount + 8 + 68;
        readPlus(dots, test.dircount - 1, maxcount, 10005); // NFS3ERR_TOOSMALL
        const auto page = readPlus(dots, test.dircount, maxcount);
        CHECK(page.eof && page.entries.size() == 1 && page.cookie == dots.cookie + 1);
        const auto &item = page.entries.front();
        CHECK(item.name == test.name && item.id == id);
        CHECK(item.handle == Bytes(found.begin() + 4, found.begin() + attrs));
        request(12, entry(test.name), 0);
    }
    puts("PASS CP932 READDIRPLUS: 3/4/5-byte names, exact dircount retry, maxcount and LOOKUP identity");
}

static void checkCp932()
{
    // U+8868 ends in 0x5c in Windows code page 932.
    const char *name = "\x95\x5c.txt", *renamed = "new-\x95\x5c";
    CHECK(ValidNfsComponent(name, 932) && ValidNfsComponent(renamed, 932));
    CHECK(!ValidNfsComponent("\x95\x5c\\child", 932) && !ValidNfsComponent("\x95", 932));
    CHECK(!ValidNfsComponent(name, 1252));
    if (GetACP() != 932) {
        puts("SKIP CP932 filesystem calls: Windows did not select code page 932");
        return;
    }
    checkCp932Pagination();
    std::string target;
    CHECK(FormatLinkTarget("link", L"dir\\\u8868.txt", target));
    CHECK(target == std::string("dir/") + name);
    CHECK(FormatLinkTarget("link", L"\u8868", target) && target == "\x95\x5c");
    CHECK(!FormatLinkTarget("link", L"\xD83D\xDE00", target));
    puts("PASS CP932 relative symlink target, separators and unrepresentable characters");
    checkSymlink(name);
    create(name, 2, 0);
    const auto original = lookup(name);
    writeData(original, 2, 0);
    renameEntry(name, renamed, 0);
    CHECK(lookup(renamed) == original);
    CHECK(contents(root + "\\" + renamed) == "DATA");
    request(12, entry(renamed), 0);
    request(3, entry(renamed), 2);
    puts("PASS CP932 CREATE/LOOKUP/WRITE/RENAME/REMOVE and real separator rejection");

    // Both the parent and child contain a DBCS trail byte equal to '\\'.
    const auto parent = directory;
    CHECK(CreateDirectoryA((root + "\\" + renamed).c_str(), nullptr));
    directory = lookup(renamed);
    create(name, 2, 0);
    const auto nested = lookup(name);
    CHECK(lookup(name) == nested);
    writeData(nested, 2, 0);
    CHECK(contents(root + "\\" + renamed + "\\" + name) == "DATA");
    request(12, entry(name), 0);
    directory = parent;
    request(13, entry(renamed), 0);
    puts("PASS CP932 nested lookup and handle path reconstruction");
}

static void afterRestart()
{
    auto other = handle(root + "\\other");
    std::string previous = contents(root + "\\state");
    CHECK(previous.size() == other.size() + 8);
    Bytes old(previous.begin(), previous.end()-8), verifier(previous.end()-8, previous.end());
    CHECK(get(other, 4) == get(old, 4)); // same slot, different object
    writeData(old, 2, 70);
    commit(old, 70);
    CHECK(contents(root + "\\other") == "KEEP");
    CHECK(commit(other, 0) != verifier);
    create("first", 2, 0);
    create("first", 2, 17, 43);
    CHECK(contents(root + "\\first") == "DATA");
    puts("PASS restart: stale handle rejected, verifier changed, EXCLUSIVE replay preserved");
}

int main(int argc, char **argv)
{
    program.SetLogOn(false);
    const bool restricted = argc == 2 && !strcmp(argv[1], "--restricted-creation-share");
    if (restricted || (argc == 2 && !strcmp(argv[1], "--creation-share"))) {
        const char *base = getenv(restricted ? "WINNFSD_RESTRICTED_UNC_ROOT" : "WINNFSD_TEST_UNC_ROOT");
        CHECK(base && !strncmp(base, "\\\\", 2));
        CHECK(strncmp(base, "\\\\?\\", 4) != 0);
        root = std::string("\\\\?\\UNC\\") + (base + 2) + "\\creation-" + std::to_string(GetCurrentProcessId());
        CHECK(CreateDirectoryA(root.c_str(), NULL));
        printf("Creation fixture %s\n", root.c_str());
        RegisterNfsExportRoot(root.c_str());
        directory = handle(root);
        if (!restricted) {
            checkUncFirstPage();
            checkCreationRetry(false, false);
        }
        checkCreationRetry(true, restricted);
        if (!restricted) CHECK(RemoveDirectoryA(root.c_str()));
        puts(restricted ? "PASS UNC creation retry: restricted ACL" : "PASS UNC creation retry: rollback and injected denial");
        return 0;
    }
    char cwd[MAX_PATH];
    const DWORD cwdLength = GetCurrentDirectoryA(MAX_PATH, cwd);
    CHECK(cwdLength && cwdLength < MAX_PATH);
    bool cp932 = argc == 2 && strcmp(argv[1], "--cp932") == 0;
    std::string pid = argc > 1 && !cp932 ? argv[1] : std::to_string(GetCurrentProcessId());
    CHECK(pid.find_first_not_of("0123456789") == std::string::npos);
    root = std::string("\\\\?\\") + cwd + "\\build-codex\\storage-" + pid;
    if (argc == 1 || cp932) CHECK(CreateDirectoryA(root.c_str(), NULL));
    // Match MOUNT even when the working directory contains an 8.3 alias.
    HANDLE dir = CreateFileA(root.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);
    CHECK(dir != INVALID_HANDLE_VALUE);
    std::vector<char> canonical(32768);
    const DWORD length = GetFinalPathNameByHandleA(dir, canonical.data(),
        static_cast<DWORD>(canonical.size()), FILE_NAME_NORMALIZED);
    CHECK(length && length < canonical.size());
    CloseHandle(dir);
    root.assign(canonical.data(), length);
    RegisterNfsExportRoot(root.c_str());
    directory = handle(root);
    if (cp932) {
        checkCp932();
        CHECK(RemoveDirectoryA(root.c_str()));
        return 0;
    }
    if (argc == 3) {
        fault = strcmp(argv[2], "write") == 0 ? StopBeforeWrite : StopBeforePublish;
        create("interrupted", 2, 0);
        return 2; // The requested interruption did not happen.
    }
    if (argc == 2) { afterRestart(); return 0; }

    const auto first = root + "\\first", other = root + "\\other", link = root + "\\alias";
    // Seed slot 1 in the first process before any unrelated lookup.
    create("first", 2, 0);
    Bytes original = handle(first);
    flushes = 0;
    Bytes verifier = writeData(original, 0, 0);
    CHECK(verifier != Bytes(8) && flushes == 1 && contents(first) == "DATA");
    CHECK(writeData(original, 1, 0) == verifier);
    CHECK(writeData(original, 2, 0) == verifier && flushes == 3);
    CHECK(commit(original, 0) == verifier);
    writeData(original, 2, 22, 3);
    writeData(original, 3, 22);
    fault = ShortWrite;
    const unsigned beforeShort = flushes;
    CHECK(writeData(original, 2, 0, 4, 0, "NEXT", 4, 3) == verifier);
    CHECK(flushes == beforeShort + 1 && contents(first) == "NEXA");
    writeData(original, 2, 5, 1, 3, "T---", 1); // No progress.
    CHECK(flushes == beforeShort + 1 && contents(first) == "NEXA");
    fault = None;
    CHECK(writeData(original, 2, 0, 1, 3, "T---", 1, 1) == verifier);
    CHECK(contents(first) == "NEXT");
    fault = ShortWriteFlushError;
    writeData(original, 2, 5);
    CHECK(flushes == beforeShort + 3);
    fault = FullDisk; writeData(original, 0, 28);
    fault = FlushError; writeData(original, 2, 5); writeData(original, 0, 5);
    fault = None;
    CHECK(writeData(original, 0, 0) == verifier);
    puts("PASS WRITE/COMMIT: stable replies, partial I/O, disk full and flush failures");

    create("first", 1, 17);
    create("first", 0, 0);
    create("first", 2, 0);
    create("first", 2, 17, 43);
    CHECK(contents(first) == "DATA");
    fault = ShortWrite;
    create("other", 2, 5);
    CHECK(GetFileAttributesA(other.c_str()) == INVALID_FILE_ATTRIBUTES);
    fault = FlushError;
    create("other", 2, 5);
    fault = None;
    CHECK(GetFileAttributesA(other.c_str()) == INVALID_FILE_ATTRIBUTES);
    create("other", 1, 0);
    save(other, "KEEP", 4);
    create("other", 2, 17);
    Bytes state = original;
    state.insert(state.end(), verifier.begin(), verifier.end());
    save(root + "\\state", state.data(), state.size());
    CHECK(_spawnl(_P_WAIT, argv[0], argv[0], pid.c_str(), (char*)NULL) == 0);
    puts("PASS CREATE: guarded, unchecked and exclusive collisions");

    for (auto point : {"write", "publish"}) {
        const int expected = strcmp(point, "write") == 0 ? 80 : 81;
        CHECK(_spawnl(_P_WAIT, argv[0], argv[0], pid.c_str(), point, (char*)NULL) == expected);
        const auto interrupted = root + "\\interrupted";
        CHECK(GetFileAttributesA(interrupted.c_str()) == INVALID_FILE_ATTRIBUTES);
        create("interrupted", 2, 0);
        create("interrupted", 2, 0);
        create("interrupted", 2, 17, 43);
        CHECK(DeleteFileA(interrupted.c_str()));
    }
    flushes = 0;
    fault = CompetingCreate;
    create("race", 2, 17);
    fault = None;
    CHECK(contents(root + "\\race") == "KEEP");
    CHECK(DeleteFileA((root + "\\race").c_str()));
    puts("PASS EXCLUSIVE: process exits before write/publication, retry and competing creator");

    checkCrossExportRename();
    checkDirectoryReplacement();
#ifdef WINNFSD_RPC_TEST
    checkReplyLimits();
    checkIndependentRpc();
    checkRenameRetry(false);
    checkRenameRetry(true);
    puts("PASS RPC GETATTR during RENAME retry, independent replies and stale parent rejection");
#endif
    checkCaseRename(original);
    renameEntry("first", "first", 0);
    CHECK(CreateHardLinkA(link.c_str(), first.c_str(), NULL));
    const auto alias = lookup("alias");
    checkLinkIds(original, alias);
    renameEntry("first", "alias", 0);
    CHECK(contents(first) == "DATA" && contents(link) == "DATA");
    request(12, entry("ALIAS"), 0);
    CHECK(CreateHardLinkA(link.c_str(), first.c_str(), NULL));
    request(1, alias, 70);
    CHECK(lookup("alias") != alias && lookup("first") == original);
    CHECK(DeleteFileA(link.c_str()));
    HANDLE locked = CreateFileA(first.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(locked != INVALID_HANDLE_VALUE);
    renameEntry("first", "other", 13);
    CloseHandle(locked);
    CHECK(contents(first) == "DATA" && contents(other) == "KEEP");
    moveFault = MoveFault::ReplaceTarget;
    renameEntry("first", "other", 13);
    CHECK(moveFault == MoveFault::None && contents(first) == "DATA" && contents(other) == "KEEP");
    CHECK(DeleteFileA((root + "\\saved").c_str()));
    auto replaced = handle(other);
    moveFault = MoveFault::DenyOnce;
    renameEntry("first", "other", 0);
    CHECK(moveFault == MoveFault::None);
    CHECK(contents(other) == "DATA" && GetFileAttributesA(first.c_str()) == INVALID_FILE_ATTRIBUTES);
    CHECK(commit(original, 0) == verifier);
    commit(replaced, 70);
    create("other", 0, 0, 0, true);
    CHECK(contents(other).empty());
    puts("PASS RENAME: self, hardlink, sharing failure, replacement and handle identity");
    for (unsigned mode : {0u, 1u, 2u}) {
        fault = FailCreateLookup;
        const auto reply = create("optional", mode, 0);
        fault = None;
        CHECK(get(reply, 4) == 0 && get(reply, 8) == 0); // absent handle and attributes
        const auto file = lookup("optional");
        writeData(file, 2, 0);
        CHECK(contents(root + "\\optional") == "DATA");
        if (mode == 2) {
            fault = FailCreateLookup;
            const auto replay = create("optional", mode, 0);
            fault = None;
            CHECK(get(replay, 4) == 0 && get(replay, 8) == 0);
            CHECK(lookup("optional") == file && contents(root + "\\optional") == "DATA");
        }
        request(12, entry("optional"), 0);
    }
    puts("PASS CREATE: unavailable post-op identity in all modes and EXCLUSIVE replay");
    checkFsstat();
    checkRegularFileType();
    checkCreationAttributes();
    checkCreationRetry(false, false);
    checkCreationRetry(true, false);
    checkOpenFailures();
    checkLookupConflict(ConflictAction::PublishWinner);
    checkLookupConflict(ConflictAction::RetireOriginal);
    checkCreatedIdentity();
    checkMkdir();
    checkMkdirRollback();
    checkHardLink();
    checkRemovalTypes();
    checkReadRanges();
    checkMetadata();
    checkTimestampPrecision();
    checkGuardedSetattr();
    checkIndependentListings();
    checkDirectoryIds();
    checkDirectoryWindows();
    checkLateReaders();
    checkPlusPagination();
    checkRenameDuringScan();
    checkWriteBoundaries();
    checkLargeWrites();
    checkSharedWrites();
    checkOverlappingWrites(false);
    checkOverlappingWrites(true);
    checkSymlink("target");
    CHECK(DeleteFileA(other.c_str()) && DeleteFileA((root + "\\state").c_str()));
    CHECK(RemoveDirectoryA(root.c_str()));
    return 0;
}
