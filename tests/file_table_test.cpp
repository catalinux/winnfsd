#include "../src/FileTable.h"
#include "../src/FileTree.h"
#include "../src/conv.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <stdio.h>
#include <string>
#include <thread>
#include <system_error>
#include <vector>
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")

extern void RemovePathFromFileTable(char *path);

#ifdef WINNFSD_TABLE_TEST
bool NfsTestForceRemoteSweep;
extern bool NfsTestWaitForSweep();
extern void NfsTestTableSizes(size_t &, size_t &, size_t &);

static bool sampleTable(unsigned deletions)
{
    size_t occupied, freeSlots, capacity;
    NfsTestTableSizes(occupied, freeSlots, capacity);
    PROCESS_MEMORY_COUNTERS_EX memory = {};
    DWORD handles;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&memory),
                              sizeof(memory)) || !GetProcessHandleCount(GetCurrentProcess(), &handles))
        return false;
    // The slot vector never shrinks, so capacity is also its high-water mark.
    printf("Table after %u deletions: occupied=%zu free=%zu capacity=%zu private=%zu handles=%lu\n",
           deletions, occupied, freeSlots, capacity, memory.PrivateUsage, handles);
    return occupied && occupied + freeSlots <= capacity;
}
static ULONGLONG sweepClock;
static unsigned probes, slowProbe;
static HANDLE probeStarted, lookupDone;
static HANDLE exiting;
static bool failProbe;
static bool overlapped;
ULONGLONG NfsTestSweepTicks(bool completed)
{
    if (completed && failProbe) {
        failProbe = false;
        throw std::system_error(std::make_error_code(std::errc::io_error));
    }
    if (completed && ++probes == 1) {
        SetEvent(probeStarted);
        overlapped = WaitForSingleObject(lookupDone, 5000) == WAIT_OBJECT_0;
        sweepClock += 50;
    } else if (completed && probes == slowProbe) sweepClock += 50;
    return sweepClock;
}
#endif

static bool copyHandle(const char *path, unsigned char (&out)[64]) {
    unsigned char *handle = GetFileHandle(path);
    if (!handle) return false;
    memcpy(out, handle, sizeof(out));
    return true;
}

#ifdef WINNFSD_TABLE_TEST
// The parent owns the files. Fail the first task, collect its exception
// on the next insertion, then leave a second task running across main().
static int shutdownChild(const char *base, const std::string &key)
{
    NfsTestForceRemoteSweep = true;
    std::string root(base);
    RegisterNfsExportRoot(base);
    exiting = OpenEventA(EVENT_MODIFY_STATE, FALSE, (key + "-exit").c_str());
    lookupDone = OpenEventA(SYNCHRONIZE, FALSE, (key + "-release").c_str());
    probeStarted = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    if (!exiting || !lookupDone || !probeStarted) return 70;
    auto add = [&](unsigned i) {
        const auto path = root + (i == 6 ? "\\5\\" : "\\") + std::to_string(i);
        return GetFileHandle(path.c_str()) != nullptr;
    };
    failProbe = true;
    for (unsigned i = 0; i < 256; ++i) if (!add(i)) return 71;
    if (!NfsTestWaitForSweep() || failProbe) return 72;
    try {
        if (!add(256)) return 73;
    } catch (const std::system_error &) {
        return 74;
    }
    sweepClock += 1000;
    for (unsigned i = 257; i < 275; ++i) if (!add(i)) return 75;
    if (WaitForSingleObject(probeStarted, 5000) != WAIT_OBJECT_0) return 76;
    return std::atexit([] { SetEvent(exiting); }) == 0 ? 0 : 77;
}

static bool checkShutdown(const std::string &root)
{
    const auto key = "Local\\winnfsd-" + std::to_string(GetCurrentProcessId());
    NfsFile leaving(CreateEventA(nullptr, TRUE, FALSE, (key + "-exit").c_str()));
    NfsFile release(CreateEventA(nullptr, TRUE, FALSE, (key + "-release").c_str()));
    char exe[MAX_PATH];
    const DWORD length = GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (!leaving || !release || !length || length >= MAX_PATH) return false;
    std::string args = "test --shutdown-sweep \"" + root + "\" " + key;
    STARTUPINFOA startup = {sizeof(startup)};
    PROCESS_INFORMATION child = {};
    if (!CreateProcessA(exe, &args[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &startup, &child)) return false;
    NfsFile process(child.hProcess), thread(child.hThread);
    HANDLE events[] = {leaving.get(), process.get()};
    const auto state = WaitForMultipleObjects(2, events, FALSE, 30000);
    const bool waiting = state == WAIT_OBJECT_0 && WaitForSingleObject(process.get(), 100) == WAIT_TIMEOUT;
    const auto start = std::chrono::steady_clock::now();
    SetEvent(release.get());
    if (WaitForSingleObject(process.get(), 10000) != WAIT_OBJECT_0) {
        TerminateProcess(process.get(), 78);
        WaitForSingleObject(process.get(), 5000);
        return false;
    }
    DWORD code;
    if (!GetExitCodeProcess(process.get(), &code)) return false;
    printf("Sweep shutdown: waiting=%d exit=%lu %.3f ms after release\n", waiting, code,
           std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-start).count());
    return waiting && code == 0;
}

// Start with an empty table so the first sample is the deleted file in
// slot zero. Exercise the same worker on local CI and real UNC exports.
static int checkRemoteSweep()
{
    const char *unc = getenv("WINNFSD_TEST_UNC_ROOT");
    NfsTestForceRemoteSweep = !unc || !*unc;
    std::string root = NfsTestForceRemoteSweep ? "build-codex" : unc;
    root += "\\sweep-" + std::to_string(GetCurrentProcessId());
    if (!CreateDirectoryA(root.c_str(), NULL)) return 50;
    RegisterNfsExportRoot(root.c_str());
    auto name = [&](unsigned i) {
        return root + (i == 6 ? "\\5\\" : "\\") + std::to_string(i);
    };
    auto create = [&](unsigned i) {
        if (i == 5) return CreateDirectoryA(name(i).c_str(), NULL) != FALSE;
        HANDLE file = CreateFileA(name(i).c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
        return file != INVALID_HANDLE_VALUE && CloseHandle(file);
    };
    constexpr unsigned files = 275;
    unsigned char handles[files][64];
    auto lookup = [&](unsigned i) { return copyHandle(name(i).c_str(), handles[i]); };
    for (unsigned i = 0; i < files; ++i)
        if (!create(i) || (i < 255 && !lookup(i))) return 51;
    if (!checkShutdown(root)) return 66;
    if (!DeleteFileA(name(0).c_str())) return 52;
    probeStarted = CreateEvent(NULL, TRUE, FALSE, NULL);
    lookupDone = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!probeStarted || !lookupDone) return 53;

    // The first probe cannot finish until this same thread has returned
    // from the triggering lookup and completed another insertion.
    const auto start = std::chrono::steady_clock::now();
    const bool inserted = lookup(255);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const bool progress = inserted && WaitForSingleObject(probeStarted, 5000) == WAIT_OBJECT_0 && lookup(256);
    SetEvent(lookupDone);
    if (!NfsTestWaitForSweep() || !progress || !overlapped || probes != 1) return 54;
    CloseHandle(probeStarted);
    CloseHandle(lookupDone);

    // Collect the result, then reuse the missing slot during backoff.
    std::string path;
    if (!lookup(257) || !lookup(258) || probes != 1 ||
        memcmp(handles[0], handles[258], sizeof(unsigned)) || !memcmp(handles[0], handles[258], 32) ||
        GetFilePath(handles[0], path) || !GetFilePath(handles[258], path) || path != name(258) ||
        !GetFilePath(handles[1], path) || path != name(1)) return 55;
    // A direct check must still see deletion during the pause.
    if (!DeleteFileA(name(3).c_str()) || GetFilePath(handles[3], path)) return 56;

    // Both names disappear during the second batch. Restore and validate
    // the same file at slot 1, but issue a new generation for slot 2.
    sweepClock += 1000;
    const auto parked = root + "\\parked";
    if (!MoveFileA(name(1).c_str(), parked.c_str()) || !DeleteFileA(name(2).c_str()) ||
        !lookup(259) || !NfsTestWaitForSweep() || probes != 3 ||
        !MoveFileA(parked.c_str(), name(1).c_str()) ||
        !GetFilePath(handles[1], path) || path != name(1)) return 57;
    auto replaced = name(2);
    RemovePathFromFileTable(&replaced[0]);
    // Slot 3 will take the entire time budget. Slot 4 must be sampled
    // after the pause even though its path was already copied.
    slowProbe = 4;
    if (!DeleteFileA(name(4).c_str())) return 61;
    unsigned char replacement[64];
    if (!create(2) || !copyHandle(replaced.c_str(), replacement) || !NfsTestWaitForSweep() ||
        memcmp(handles[2], replacement, sizeof(unsigned)) || !memcmp(handles[2], replacement, 32) ||
        GetFilePath(handles[2], path) || !GetFilePath(replacement, path) || path != replaced ||
        !GetFilePath(handles[1], path) || path != name(1)) return 58;
    if (!lookup(260) || probes != 4) return 62;
    sweepClock += 1000;
    // The next batch sees both slot 4 and directory 5 missing. Reopening
    // its child after restoring the directory must protect the whole path.
    if (!MoveFileA(name(5).c_str(), parked.c_str()) || !lookup(261) || !NfsTestWaitForSweep() ||
        !MoveFileA(parked.c_str(), name(5).c_str()) ||
        !GetFilePath(handles[6], path) || path != name(6)) return 64;
    if (!lookup(262) || !NfsTestWaitForSweep() ||
        !GetFilePath(handles[6], path) || path != name(6) ||
        !GetFilePath(handles[5], path) || path != name(5)) return 65;
    if (!lookup(263) || !NfsTestWaitForSweep() || memcmp(handles[4], handles[263], sizeof(unsigned)) ||
        GetFilePath(handles[4], path) || !GetFilePath(handles[263], path) || path != name(263)) return 63;
    for (unsigned i = 1; i < files; ++i)
        if (i != 3 && i != 4 && i != 5 && !DeleteFileA(name(i).c_str())) return 59;
    if (!RemoveDirectoryA(name(5).c_str()) || !RemoveDirectoryA(root.c_str())) return 60;
    printf("PASS %s sweep: triggering lookup %.3f ms, nonblocking probe, backoff and generation reuse\n",
           NfsTestForceRemoteSweep ? "simulated remote" : "UNC",
           std::chrono::duration<double, std::milli>(elapsed).count());
    return 0;
}
#endif

// Synthetic paths exercise deep and UNC trees without depending on MAX_PATH
// or a network share. Remove both roots before the file table uses the shared tree.
static bool checkDeepTree()
{
    CFileTree files;
    const std::string drive = "C:\\", share = "\\\\server\\share";
    auto *base = files.AddItem(drive.c_str());
    const auto original = drive + "folder";
    std::string path = original;
    auto *folder = files.AddItem(path.c_str());
    auto *leaf = folder;
    for (unsigned i = 0; i < 128; ++i) {
        path += "\\long-component-" + std::to_string(i);
        leaf = files.AddItem(path.c_str());
    }
    std::string result;
    files.GetNodeFullPath(leaf, result);
    if (result != path || files.FindFileItemForPath(path.c_str()) != leaf ||
        files.FindFileItemForPath((path + "-missing").c_str())) return false;

    auto *remote = files.AddItem(share.c_str());
    const auto moved = share + "\\renamed";
    files.RenameItem(folder, moved.c_str());
    const auto expected = moved + path.substr(original.size());
    files.GetNodeFullPath(leaf, result);
    if (result != expected || files.FindFileItemForPath(expected.c_str()) != leaf ||
        files.FindFileItemForPath(path.c_str())) return false;
    files.RemoveItem(remote);
    files.RemoveItem(base);
    puts("PASS deep tree: drive root, UNC move, lookup and reconstruction");
    return true;
}

int main(int argc, char **argv) {
#ifdef WINNFSD_TABLE_TEST
    if (argc == 4 && !strcmp(argv[1], "--shutdown-sweep")) return shutdownChild(argv[2], argv[3]);
    if (argc == 2 && !strcmp(argv[1], "--remote-sweep")) return checkRemoteSweep();
#endif
    if (!checkDeepTree()) return 78;
    if (_conv_from_utf8(NULL) || _conv_to_932(NULL) || _utf8_to_932("\xff")) return 1;
    wchar_t *empty = _conv_from_utf8("");
    if (!empty || *empty) return 2;
    delete[] empty;

    char cwd[MAX_PATH];
    if (!GetCurrentDirectoryA(MAX_PATH, cwd)) return 8;
    std::string root = std::string(cwd) + "\\build-codex\\table-test-" + std::to_string(GetCurrentProcessId());
    std::string child = root + "\\child", leaf = child + "\\leaf";
    if (!CreateDirectoryA(root.c_str(), NULL) || !CreateDirectoryA(child.c_str(), NULL) ||
        !CreateDirectoryA(leaf.c_str(), NULL)) return 9;
    HANDLE rootHandle = CreateFileA(root.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);
    char canonicalRoot[MAX_PATH];
    if (rootHandle == INVALID_HANDLE_VALUE ||
        !GetFinalPathNameByHandleA(rootHandle, canonicalRoot, MAX_PATH, FILE_NAME_NORMALIZED)) return 18;
    CloseHandle(rootHandle);
    RegisterNfsExportRoot(canonicalRoot);
    root = canonicalRoot;
    child = root + "\\child";
    leaf = child + "\\leaf";
    unsigned char a[64], b[64], c[64];
    if (!copyHandle(root.c_str(), a) || !copyHandle(child.c_str(), b) || !copyHandle(leaf.c_str(), c)) return 3;
    std::string path;
    if (!GetFilePath(c, path) || path != leaf) return 4;
    const auto deep = leaf + "\\deep";
    unsigned char deepHandle[64], repeated[64];
    if (!CreateDirectoryA(deep.c_str(), NULL) || !copyHandle(deep.c_str(), deepHandle) ||
        !copyHandle(deep.c_str(), repeated) || memcmp(deepHandle, repeated, sizeof(repeated)) ||
        !GetFilePath(deepHandle, path) || path != deep) return 28;
    const auto dest = root + "\\uncached", sub = dest + "\\sub", renamed = sub + "\\renamed";
    if (!CreateDirectoryA(dest.c_str(), NULL) || !CreateDirectoryA(sub.c_str(), NULL)) return 30;
    const auto moveError = RenameDirectory(leaf.c_str(), renamed.c_str());
    if (moveError != ERROR_SUCCESS) {
        fprintf(stderr, "Move to uncached parent failed with Windows error %lu\n", moveError);
        return 31;
    }
    if (!GetFilePath(deepHandle, path) || path != renamed + "\\deep") return 32;
    if (!copyHandle(renamed.c_str(), repeated) || memcmp(c, repeated, sizeof(c))) return 33;
    if (RenameDirectory(renamed.c_str(), leaf.c_str()) != ERROR_SUCCESS) return 34;
    if (!RemoveDirectoryA(sub.c_str()) || !RemoveDirectoryA(dest.c_str())) return 35;
    RemovePathFromFileTable(&child[0]);
    path.clear();
    if (GetFilePath(b, path) || GetFilePath(c, path) || GetFilePath(deepHandle, path)) return 5;
    if (!RemoveDirectoryA(deep.c_str())) return 29;
    RemovePathFromFileTable(&root[0]);
    if (GetFilePath(a, path) || !copyHandle(root.c_str(), a)) return 6;

    std::string original = root + "\\original", moved = root + "\\moved";
    HANDLE file = CreateFileA(original.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 10;
    CloseHandle(file);
    unsigned char oldHandle[64], newHandle[64];
    if (!copyHandle(original.c_str(), oldHandle)) return 11;

    // A cross-directory move preserves the handle and frees the old name.
    const std::string nested = child + "\\original";
    if (!copyHandle(child.c_str(), b) || RenameDirectory(original.c_str(), nested.c_str()) != ERROR_SUCCESS ||
        !copyHandle(nested.c_str(), newHandle) || memcmp(oldHandle, newHandle, sizeof(oldHandle))) return 24;
    file = CreateFileA(original.c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 25;
    CloseHandle(file);
    if (!copyHandle(original.c_str(), newHandle) || !memcmp(oldHandle, newHandle, sizeof(oldHandle)) ||
        !GetFilePath(oldHandle, path) || path != nested) return 26;
    if (RenameDirectory(nested.c_str(), original.c_str()) != ERROR_SUCCESS || GetFilePath(newHandle, path) ||
        !GetFilePath(oldHandle, path) || path != original) return 27;

    HANDLE opened = CreateFileA(original.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (opened == INVALID_HANDLE_VALUE || !IsExpectedOpenFile(oldHandle, (intptr_t)opened)) return 20;
    CloseHandle(opened);
    if (!GetFilePath(oldHandle, path)) return 21;
    if (!MoveFileA(original.c_str(), moved.c_str())) return 11;
    file = CreateFileA(original.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 12;
    CloseHandle(file);
    HANDLE replacement = CreateFileA(original.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (replacement == INVALID_HANDLE_VALUE || IsExpectedOpenFile(oldHandle, (intptr_t)replacement)) return 19;
    CloseHandle(replacement);
    if (!copyHandle(original.c_str(), newHandle) || !memcmp(oldHandle, newHandle, 64) ||
        GetFilePath(oldHandle, path) || !GetFilePath(newHandle, path)) return 13;
    if (!DeleteFileA(original.c_str())) return 15;
    file = CreateFileA(original.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 16;
    CloseHandle(file);
    if (GetFilePath(newHandle, path) || !copyHandle(original.c_str(), oldHandle) ||
        !memcmp(oldHandle, newHandle, 64)) return 17;
    // Keep the host file alive while repeatedly retiring its table entry.
    // The slot should be recycled immediately, with every prior handle stale.
    unsigned char firstGeneration[64];
    memcpy(firstGeneration, oldHandle, sizeof(oldHandle));
    for (unsigned i = 0; i < 2000; ++i) {
        RemovePathFromFileTable(&original[0]);
        if (!copyHandle(original.c_str(), newHandle) ||
            memcmp(oldHandle, newHandle, sizeof(unsigned)) ||
            !memcmp(oldHandle, newHandle, 32) ||
            GetFilePath(firstGeneration, path) || GetFilePath(oldHandle, path) ||
            !GetFilePath(newHandle, path) || path != original) return 36;
        memcpy(oldHandle, newHandle, sizeof(oldHandle));
    }
    puts("PASS 2000 handle generations in one slot, old handles remain stale");
    // Sharing violations are temporary. An actual host deletion frees the
    // slot even without REMOVE, and the next generation must be distinct.
    file = CreateFileA(original.c_str(), GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE || OpenNfsRead(oldHandle, path)) return 37;
    CloseHandle(file);
    if (!GetFilePath(oldHandle, path) || !DeleteFileA(original.c_str()) ||
        GetFilePath(oldHandle, path)) return 38;
    if (!copyHandle(moved.c_str(), newHandle)) return 39;
    const bool recycled = !memcmp(oldHandle, newHandle, sizeof(unsigned)) &&
                           memcmp(oldHandle, newHandle, 32) && !GetFilePath(oldHandle, path);

    // These names are never looked up again. Measure table growth using the
    // slot IDs, keeping an unrelated live handle throughout the churn.
#ifdef WINNFSD_TABLE_TEST
    probeStarted = CreateEvent(NULL, TRUE, FALSE, NULL);
    lookupDone = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!probeStarted || !lookupDone) return 45;
    const auto concurrent = root + "\\concurrent";
    if (!CreateDirectoryA(concurrent.c_str(), NULL)) return 46;
    std::thread lookupDuringProbe([&] {
        unsigned char handle[64];
        if (WaitForSingleObject(probeStarted, 10000) == WAIT_OBJECT_0 &&
            copyHandle(concurrent.c_str(), handle)) SetEvent(lookupDone);
    });
#endif
    unsigned peak = 0;
    int churnError = 0;
    for (unsigned i = 0; i < 2048; ++i) {
#ifdef WINNFSD_TABLE_TEST
        if (i % 512 == 0 && !sampleTable(i)) { churnError = 48; break; }
        if (i == 320) {
            if (!overlapped || probes != 1) { churnError = 43; break; }
            sweepClock += 1000;
        }
#endif
        const auto temporary = root + "\\host-" + std::to_string(i);
        file = CreateFileA(temporary.c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
        if (file == INVALID_HANDLE_VALUE) { churnError = 40; break; }
        CloseHandle(file);
        unsigned char handle[64];
        if (!copyHandle(temporary.c_str(), handle) || !DeleteFileA(temporary.c_str())) { churnError = 41; break; }
        unsigned slot;
        memcpy(&slot, handle, sizeof(slot));
        if (slot > peak) peak = slot;
    }
#ifdef WINNFSD_TABLE_TEST
    SetEvent(probeStarted);
    lookupDuringProbe.join();
    if (!churnError && !sampleTable(2048)) churnError = 48;
    CloseHandle(probeStarted);
    CloseHandle(lookupDone);
    if (!RemoveDirectoryA(concurrent.c_str())) return 47;
#endif
    if (churnError) return churnError;
    printf("External deletion: immediate reuse %d, peak slot %u for 2048 names\n", recycled, peak);
#ifdef WINNFSD_TABLE_TEST
    if (probes < 2) return 44;
    puts("PASS slow sweep: concurrent insertion, extra probes deferred, then reclamation resumed");
#endif
    if (!recycled || peak >= 512 || !GetFilePath(newHandle, path) || path != moved) return 42;
    DeleteFileA(moved.c_str());

    std::atomic<bool> failed(false);
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        std::string name = root + "\\thread" + std::to_string(i);
        if (!CreateDirectoryA(name.c_str(), NULL)) return 14;
        threads.emplace_back([name, &failed]() mutable {
        for (int j = 0; j < 500; ++j) {
            unsigned char handle[64];
            if (!copyHandle(name.c_str(), handle)) { failed = true; break; }
            std::string actual;
            if (!GetFilePath(handle, actual) || actual != name) { failed = true; break; }
            RemovePathFromFileTable(&name[0]);
        }
        });
    }
    for (auto &thread : threads) thread.join();

    // After 2,000 retired IDs, invalidating a branch must leave its sibling live.
    const std::string sibling = root + "\\thread0";
    unsigned char siblingHandle[64], recreated[64];
    if (!copyHandle(child.c_str(), b) || !copyHandle(leaf.c_str(), c) ||
        !copyHandle(sibling.c_str(), siblingHandle)) return 22;
    RemovePathFromFileTable(&child[0]);
    if (GetFilePath(b, path) || GetFilePath(c, path) ||
        !GetFilePath(siblingHandle, path) || path != sibling ||
        !copyHandle(child.c_str(), recreated) || !memcmp(recreated, b, sizeof(b))) return 23;
    RemovePathFromFileTable(&root[0]);
    for (int i = 0; i < 4; ++i) RemoveDirectoryA((root + "\\thread" + std::to_string(i)).c_str());
    RemoveDirectoryA(leaf.c_str());
    RemoveDirectoryA(child.c_str());
    RemoveDirectoryA(root.c_str());
    if (failed) return 7;
    puts("conversion, subtree invalidation and concurrent table operations passed");
    return 0;
}
