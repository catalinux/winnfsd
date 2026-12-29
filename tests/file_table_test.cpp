#include "../src/FileTable.h"
#include "../src/conv.h"
#include <atomic>
#include <cstring>
#include <stdio.h>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

extern void RemovePathFromFileTable(char *path);

#ifdef WINNFSD_TABLE_TEST
static ULONGLONG sweepClock;
static unsigned probes;
static HANDLE probeStarted, lookupDone;
static bool overlapped;
ULONGLONG NfsTestSweepTicks(bool completed)
{
    if (completed && ++probes == 1) {
        SetEvent(probeStarted);
        overlapped = WaitForSingleObject(lookupDone, 5000) == WAIT_OBJECT_0;
        sweepClock += 50;
    }
    return sweepClock;
}
#endif

static bool copyHandle(const char *path, unsigned char (&out)[64]) {
    unsigned char *handle = GetFileHandle(path);
    if (!handle) return false;
    memcpy(out, handle, sizeof(out));
    return true;
}

int main() {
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
