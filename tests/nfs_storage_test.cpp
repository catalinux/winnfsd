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
#include <process.h>
#include <string>
#include <vector>
#ifdef WINNFSD_RPC_TEST
#include "../src/RPCServer.h"
#include <thread>
#endif

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "storage test line %d failed: %s (Windows %lu)\n", __LINE__, #expr, GetLastError()); \
    exit(1); } } while (0)

using Bytes = std::vector<unsigned char>;
static CNFS3Prog program;
static std::string root;
static Bytes directory;
static unsigned flushes;
static unsigned directoryScans;
static thread_local unsigned pathResolutions;

void NfsTestResolveOpenPath()
{
    ++pathResolutions;
}

enum Fault { None, ShortWrite, FullDisk, FlushError, ShortWriteFlushError, StopBeforeWrite, StopBeforePublish, CompetingCreate, FailCreateLookup, OpenHostWriter };
static Fault fault;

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

void NfsTestDirectoryScan()
{
    ++directoryScans;
}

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

static Bytes request(unsigned procedure, const Bytes &args, unsigned expected)
{
    CSocketStream stream;
    memcpy(stream.GetInput(), args.data(), args.size());
    stream.SetInputSize((unsigned)args.size());
    char remote[] = "127.0.0.1";
    ProcessParam param = {3, procedure, remote};
    CHECK(program.Process(&stream, &stream, &param) == PRC_OK);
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

static Bytes writeData(Bytes b, unsigned stable, unsigned status, unsigned count = 4,
                       unsigned offset = 0, const char (&payload)[5] = "DATA",
                       unsigned payloadLength = 4, unsigned expectedWritten = 4)
{
    word(b, 0); word(b, offset); word(b, count); word(b, stable);
    blob(b, payload, payloadLength);
    Bytes reply = request(7, b, status);
    if (status) return {};
    CHECK(reply.size() >= 16 && get(reply, reply.size()-16) == expectedWritten);
    CHECK(get(reply, reply.size()-12) == 2); // FILE_SYNC, including UNSTABLE requests
    return Bytes(reply.end()-8, reply.end());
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
    void call(unsigned procedure, const Bytes &args, unsigned status) {
        Bytes input;
        const unsigned xid = 100 + procedure;
        for (unsigned value : {xid, 0u, 2u, 100003u, 3u, procedure, 0u, 0u, 0u, 0u})
            word(input, value);
        input.insert(input.end(), args.begin(), args.end());
        CSocketStream stream;
        memcpy(stream.GetInput(), input.data(), input.size());
        stream.SetInputSize((unsigned)input.size());
        char host[] = "127.0.0.1";
        CHECK(Process(SOCK_DGRAM, &stream, &stream, host) == PRC_OK);
        const Bytes reply(stream.GetOutput(), stream.GetOutput() + stream.GetOutputSize());
        CHECK(get(reply, 0) == xid && get(reply, 20) == 0 && get(reply, 24) == status);
        if (procedure == 1) CHECK(reply.size() == 112 && get(reply, 28) == 2);
    }
};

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

void NfsTestBeforeAttributes()
{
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
    const auto file = lookup("metadata");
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

    const auto moved = path + "-old";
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

static void checkLockedRead()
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

    auto read = [&](unsigned offset, unsigned count, unsigned status) {
        Bytes args = file;
        word(args, 0); word(args, offset); word(args, count);
        const auto reply = request(6, args, status);
        const size_t pos = 8 + (get(reply, 4) ? 84 : 0);
        CHECK(reply.size() >= pos);
        return Bytes(reply.begin() + pos, reply.end());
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
    CHECK(get(read(9, 4, 0), 4) == 1);
    request(12, entry("locked"), 0);
    puts("PASS READ: locked range, adjacent prefix, short read, zero count and EOF");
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

static void checkDirectoryWindows()
{
    const std::string path = root + "\\window-pages";
    CHECK(CreateDirectoryA(path.c_str(), NULL));
    std::vector<std::string> expected;
    for (unsigned i = 0; i < 1100; ++i) {
        expected.push_back("entry-" + std::to_string(i));
        save(path + "\\" + expected.back(), "", 0);
    }

    const auto dir = lookup("window-pages");
    checkDotEntries(directory, directory);
    checkDotEntries(dir, directory);
    auto page = [&](unsigned cookie, unsigned high, unsigned low, unsigned status = 0) {
        Bytes args = dir;
        word(args, 0); word(args, cookie); word(args, high); word(args, low); word(args, 4096);
        return request(16, args, status);
    };
    directoryScans = 0;
    unsigned cookie = 0, high = 0, low = 0;
    bool eof = false;
    std::vector<std::string> actual;
    for (unsigned pages = 0; !eof && pages < 120; ++pages) {
        const auto reply = page(cookie, high, low);
        size_t pos = 8 + (get(reply, 4) ? 84 : 0);
        high = get(reply, pos);
        low = get(reply, pos + 4);
        pos += 8;
        const unsigned before = cookie;
        while (get(reply, pos)) {
            pos += 12; // presence and fileid
            const unsigned length = get(reply, pos);
            pos += 4;
            CHECK(length <= reply.size() - pos);
            const std::string name(reply.begin() + pos, reply.begin() + pos + length);
            if (name != "." && name != "..") actual.push_back(name);
            pos += (length + 3) & ~3u;
            CHECK(get(reply, pos) == 0 && get(reply, pos + 4) == cookie + 1);
            cookie = get(reply, pos + 4);
            pos += 8;
        }
        eof = get(reply, pos + 4) != 0;
        CHECK(eof || cookie > before);
    }
    CHECK(eof);
    std::sort(expected.begin(), expected.end());
    std::sort(actual.begin(), actual.end());
    CHECK(actual == expected);
    const unsigned work = directoryScans;
    CHECK(work == cookie); // One native scan per returned name, including dot entries.
    page(5, high, low); // Previous windows remain usable for a retried request.
    CHECK(directoryScans == work);
    const auto restart = page(0, 0, 0);
    const unsigned restartWork = directoryScans;
    CHECK(restartWork > work);
    const size_t verifier = 8 + (get(restart, 4) ? 84 : 0);
    high = get(restart, verifier);
    low = get(restart, verifier + 4);
    page(cookie, high, low);
    const unsigned tailWork = directoryScans;
    CHECK(tailWork > restartWork); // A later window from the old scan was discarded.
    page(cookie + 1024, high, low, 10003); // Known EOF also covers requests in a noncached window.
    CHECK(directoryScans == tailWork);
    save(path + "\\new", "", 0);
    page(5, high, low, 10003);
    CHECK(DeleteFileA((path + "\\new").c_str()));
    for (const auto &name : expected) CHECK(DeleteFileA((path + "\\" + name).c_str()));
    CHECK(RemoveDirectoryA(path.c_str()));
    printf("PASS READDIR: %u native entries scanned for 1100 files across windows\n", work);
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
    CHECK(writeData(file, 0, 0, 4, 2, "NEXT") == verifier);
    fault = None;
    CHECK(contents(path) == "DANEXTSTTAIL");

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
    const auto reply = request(5, link, 0);
    size_t pos = 8 + (get(reply, 4) ? 84 : 0);
    CHECK(get(reply, pos) == name.size() && reply.size() >= pos + 4 + name.size());
    CHECK(memcmp(reply.data() + pos + 4, name.data(), name.size()) == 0);
}

static void checkSymlink(const std::string &name)
{
    const auto path = root + "\\symbolic", target = root + "\\" + name, moved = root + "\\moved";
    auto args = entry("symbolic");
    for (int i = 0; i < 6; ++i) word(args, 0); // unset sattr3
    blob(args, name.data(), static_cast<unsigned>(name.size()));
    const auto created = request(10, args, 0);
    CHECK(get(created, 4) == 1 && get(created, 8) == NFS3_FHSIZE);
    request(10, args, 17); // An existing link must not be overwritten.
    const auto link = lookup("symbolic");
    CHECK(created.size() >= 8 + link.size() && memcmp(created.data() + 8, link.data(), link.size()) == 0);
    checkLink(link, name); // dangling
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
    char cwd[MAX_PATH];
    CHECK(GetCurrentDirectoryA(MAX_PATH, cwd));
    bool cp932 = argc == 2 && strcmp(argv[1], "--cp932") == 0;
    std::string pid = argc > 1 && !cp932 ? argv[1] : std::to_string(GetCurrentProcessId());
    CHECK(pid.find_first_not_of("0123456789") == std::string::npos);
    root = std::string("\\\\?\\") + cwd + "\\build-codex\\storage-" + pid;
    if (argc == 1 || cp932) CHECK(CreateDirectoryA(root.c_str(), NULL));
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
#ifdef WINNFSD_RPC_TEST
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
    checkLockedRead();
    checkMetadata();
    checkTimestampPrecision();
    checkGuardedSetattr();
    checkDirectoryWindows();
    checkSharedWrites();
    checkSymlink("target");
    CHECK(DeleteFileA(other.c_str()) && DeleteFileA((root + "\\state").c_str()));
    CHECK(RemoveDirectoryA(root.c_str()));
    return 0;
}
