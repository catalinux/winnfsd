#include "../src/NFS3Prog.h"
#include "../src/FileTable.h"
#include "../src/SocketStream.h"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

static HANDLE checked, replaced;
static bool completedDuringOpen;
static std::string renameBeforeOpen;

void NfsTestBeforeFileOpen(const char *path, int)
{
    if (!renameBeforeOpen.empty()) {
        completedDuringOpen = RenameDirectory(path, renameBeforeOpen.c_str()) == ERROR_SUCCESS;
        return;
    }
    SetEvent(checked);
    completedDuringOpen = WaitForSingleObject(replaced, 5000) == WAIT_OBJECT_0;
}

static bool writeFile(const std::string &path, const char *contents)
{
    HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(file, contents, (DWORD)strlen(contents), &written, NULL) && written == strlen(contents);
    CloseHandle(file);
    return ok;
}

static void put32(unsigned char *buffer, unsigned int value)
{
    buffer[0] = (unsigned char)(value >> 24); buffer[1] = (unsigned char)(value >> 16);
    buffer[2] = (unsigned char)(value >> 8); buffer[3] = (unsigned char)value;
}

// A junction exercises a real reparse point without requiring symlink privileges.
static bool makeJunction(const std::string &path, const std::string &destination)
{
    WCHAR target[MAX_PATH];
    int count = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, destination.c_str(), -1, target, MAX_PATH);
    if (count < 5 || wcsncmp(target, L"\\\\?\\", 4) != 0) return false;
    target[1] = L'?'; // extended Win32 path to NT substitute name
    alignas(REPARSE_DATA_BUFFER) unsigned char storage[MAXIMUM_REPARSE_DATA_BUFFER_SIZE] = {};
    auto *point = reinterpret_cast<REPARSE_DATA_BUFFER *>(storage);
    point->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    auto &mount = point->MountPointReparseBuffer;
    mount.SubstituteNameLength = (USHORT)((count - 1) * sizeof(WCHAR));
    mount.PrintNameOffset = (USHORT)(count * sizeof(WCHAR));
    memcpy(mount.PathBuffer, target, mount.PrintNameOffset);
    DWORD length = FIELD_OFFSET(REPARSE_DATA_BUFFER, MountPointReparseBuffer.PathBuffer) +
                   mount.PrintNameOffset + sizeof(WCHAR);
    point->ReparseDataLength = (USHORT)(length - FIELD_OFFSET(REPARSE_DATA_BUFFER, GenericReparseBuffer.DataBuffer));
    if (!CreateDirectoryA(path.c_str(), NULL)) return false;
    HANDLE dir = CreateFileA(path.c_str(), GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (dir == INVALID_HANDLE_VALUE) return false;
    DWORD returned = 0;
    bool ok = DeviceIoControl(dir, FSCTL_SET_REPARSE_POINT, point, length, NULL, 0, &returned, NULL) != 0;
    CloseHandle(dir);
    return ok;
}

enum class HostChange { Replace, Junction, Remove };

static int runRace(int procedure, unsigned int stable = 0, HostChange change = HostChange::Replace)
{
    const bool junction = change == HostChange::Junction;
    const bool missing = change == HostChange::Remove;
    char cwd[MAX_PATH];
    if (!GetCurrentDirectoryA(MAX_PATH, cwd)) return 1;
    std::string root = std::string(cwd) + "\\build-codex\\setattr-race-" + std::to_string(GetCurrentProcessId());
    if (!CreateDirectoryA(root.c_str(), NULL)) return 2;
    HANDLE directory = CreateFileA(root.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);
    char canonical[MAX_PATH];
    if (directory == INVALID_HANDLE_VALUE || !GetFinalPathNameByHandleA(directory, canonical, MAX_PATH, FILE_NAME_NORMALIZED)) return 3;
    CloseHandle(directory);
    root = canonical;
    RegisterNfsExportRoot(root.c_str());
    std::string file = root + "\\file", old = root + "\\old";
    const std::string target = root + "\\target", prepared = root + "\\prepared";
    if (junction && (!CreateDirectoryA(target.c_str(), NULL) || !makeJunction(prepared, target))) return 7;
    if (procedure != 8 && !writeFile(file, "original")) return 4;
    // The test recreates the root for each case. Refresh its generation before
    // issuing a child handle, or the new parent would retire the child.
    if (procedure == 15 && !GetFileHandle(root.c_str())) return 5;
    unsigned char *handle = GetFileHandle(procedure == 3 || procedure == 8 ? root.c_str() : file.c_str());
    if (!handle) return 5;

    CSocketStream stream;
    unsigned char *input = stream.GetInput();
    put32(input, 64);
    memcpy(input + 4, handle, 64);
    memset(input + 68, 0, 36);
    if (procedure == 2) {
        // SETATTR: only size is set, to zero; guard is absent.
        put32(input + 68 + 12, 1);
        stream.SetInputSize(104);
    } else if (procedure == 3 || procedure == 8) {
        put32(input + 68, 4);
        memcpy(input + 72, "file", 4);
        if (procedure == 8) {
            put32(input + 76, stable); // CREATE mode, followed by empty attrs or verifier
            stream.SetInputSize(stable == 2 ? 88 : 104);
        } else stream.SetInputSize(76);
    } else if (procedure == 15) {
        auto *parent = GetFileHandle(root.c_str());
        if (!parent) return 5;
        put32(input + 68, 64);
        memcpy(input + 72, parent, 64);
        put32(input + 136, 4);
        memcpy(input + 140, "link", 4);
        stream.SetInputSize(144);
    } else if (procedure == 6 || procedure == 21) {
        put32(input + 68 + 8, 1);
        stream.SetInputSize(80);
    } else {
        put32(input + 68 + 8, 1);
        put32(input + 68 + 12, stable);
        put32(input + 68 + 16, 1);
        input[68 + 20] = 'x';
        stream.SetInputSize(92);
    }
    checked = CreateEvent(NULL, TRUE, FALSE, NULL);
    replaced = CreateEvent(NULL, TRUE, FALSE, NULL);
    completedDuringOpen = false;
    unsigned char fresh[NFS3_FHSIZE] = {};
    bool replacedOk = false;
    constexpr unsigned lookupTime = 1700000000;
    std::thread worker([&]() {
        if (WaitForSingleObject(checked, 5000) == WAIT_OBJECT_0)
            replacedOk = MoveFileA(file.c_str(), old.c_str()) &&
                (missing || (junction ? MoveFileA(prepared.c_str(), file.c_str()) : writeFile(file, "replacement")));
        if (procedure == 6 && replacedOk) {
            // Rebind the slot while READ is paused between resolving and opening.
            // The late open must neither read the replacement nor evict its handle.
            auto *current = GetFileHandle(file.c_str());
            replacedOk = current != nullptr;
            if (current) memcpy(fresh, current, sizeof(fresh));
        }
        if (procedure == 3 && replacedOk) {
            // Make the directory change observable even on a coarse clock.
            HANDLE parent = CreateFileA(root.c_str(), FILE_WRITE_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS, NULL);
            const ULONGLONG ticks = 116444736000000000ULL + lookupTime * 10000000ULL;
            const FILETIME stamp = {static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
            replacedOk = parent != INVALID_HANDLE_VALUE && SetFileTime(parent, NULL, NULL, &stamp);
            if (parent != INVALID_HANDLE_VALUE) CloseHandle(parent);
        }
        SetEvent(replaced);
    });
    CNFS3Prog program;
    char remote[] = "127.0.0.1";
    ProcessParam param = { 3, (unsigned int)procedure, remote };
    int result = program.Process(&stream, &stream, &param);
    worker.join();
    if (procedure == 6) {
        std::string path;
        if (!completedDuringOpen || !GetFilePath(fresh, path) || path != file) {
            fprintf(stderr, "READ blocked concurrent handle replacement or retired the new slot\n");
            replacedOk = false;
        } else puts("PASS READ: concurrent rebinding completed before open and preserved the new handle");
    }
    const unsigned char *output = stream.GetOutput();
    const unsigned int expected = procedure == 3 ? 5 : 70; // IO for missing LOOKUP result, STALE for existing handles
    bool rejected = stream.GetOutputSize() >= 4 && output[0] == 0 && output[1] == 0 &&
        output[2] == 0 && output[3] == expected;
    if (procedure == 3) {
        unsigned char expectedTime[4];
        put32(expectedTime, lookupTime);
        rejected = rejected && stream.GetOutputSize() == 92 && output[7] == 1 &&
                   memcmp(output + 76, expectedTime, sizeof(expectedTime)) == 0;
    }
    // Neither the replacement's attributes nor the old WCC may be sent on STALE.
    if (procedure == 2 || procedure == 6 || procedure == 7 || procedure == 21) {
        const unsigned int replySize = procedure == 6 ? 8 : 12;
        const unsigned char absent[8] = {};
        rejected = rejected && stream.GetOutputSize() == replySize &&
                   memcmp(output + 4, absent, replySize - 4) == 0;
    }
    WIN32_FILE_ATTRIBUTE_DATA attrs = {};
    const bool checkOld = missing || junction;
    bool intact = GetFileAttributesExA(checkOld ? old.c_str() : file.c_str(),
        GetFileExInfoStandard, &attrs) && attrs.nFileSizeLow == (checkOld ? 8 : 11);
    if (junction) {
        DWORD flags = GetFileAttributesA(file.c_str());
        intact = intact && flags != INVALID_FILE_ATTRIBUTES && (flags & FILE_ATTRIBUTE_REPARSE_POINT);
        RemoveDirectoryA(file.c_str());
        RemoveDirectoryA(prepared.c_str());
        RemoveDirectoryA(target.c_str());
    } else if (!missing) {
        char bytes[12] = {};
        FILE *replacement = fopen(file.c_str(), "rb");
        intact = intact && replacement && fread(bytes, 1, sizeof(bytes), replacement) == 11 &&
                 strcmp(bytes, "replacement") == 0;
        if (replacement) fclose(replacement);
    }
    if (procedure == 6 && replacedOk) {
        // The old path now yields FILE_NOT_FOUND, but the generation is
        // still valid at the new path. A late cleanup must preserve it.
        renameBeforeOpen = root + "\\renamed";
        std::string resolved;
        replacedOk = !OpenNfsRead(fresh, resolved) && completedDuringOpen &&
            GetFilePath(fresh, resolved) && resolved == renameBeforeOpen;
        DeleteFileA(renameBeforeOpen.c_str());
        renameBeforeOpen.clear();
        if (replacedOk) puts("PASS READ: missing old path preserved the renamed handle");
    }
    if (procedure == 15) {
        const auto link = root + "\\link";
        intact = intact && GetFileAttributesA(link.c_str()) == INVALID_FILE_ATTRIBUTES &&
                 GetLastError() == ERROR_FILE_NOT_FOUND;
        DeleteFileA(link.c_str());
    }
    CloseHandle(checked); CloseHandle(replaced);
    DeleteFileA(file.c_str()); DeleteFileA(old.c_str()); RemoveDirectoryA(root.c_str());
    if (!completedDuringOpen || !replacedOk || result != PRC_OK || !rejected || !intact) {
        fprintf(stderr, "procedure %d, stable %u, change %d failed, status %u\n",
                procedure, stable, static_cast<int>(change), stream.GetOutputSize() >= 4 ? output[3] : 255);
        return 6;
    }
    return 0;
}

int main()
{
    if (runRace(3, 0, HostChange::Remove) || runRace(2) || runRace(6)) return 1;
    if (runRace(7, 0) || runRace(7, 2) || runRace(21)) return 1;
    if (runRace(7, 2, HostChange::Remove)) return 1;
    puts("PASS WRITE: host removal before open returns STALE and empty WCC");
    if (runRace(8, 0) || runRace(8, 1) || runRace(8, 2)) return 1;
    if (runRace(15)) return 1;
    puts("PASS LINK: host replacement before opening the source returns STALE without creating a link");
    if (runRace(2, 0, HostChange::Junction)) return 1;
    puts("PASS SETATTR: file replaced with junction returns STALE before size validation");
    puts("PASS LOOKUP, CREATE in all modes, SETATTR, READ, WRITE and COMMIT replacement races and stale XDR");
    return 0;
}
