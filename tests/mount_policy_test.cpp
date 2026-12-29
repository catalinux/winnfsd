#include "../src/MountProg.h"
#include "../src/SocketStream.h"
#include "../src/FileTable.h"
#include <windows.h>
#include <stdio.h>
#include <string>
#include <stdlib.h>
#include <fstream>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

static bool checkExports(const std::string &path)
{
    CMountProg program;
    std::vector<unsigned char> expected;
    auto verify = [&] {
        for (unsigned version : {1u, 3u}) {
            CSocketStream stream;
            char remote[] = "127.0.0.1";
            ProcessParam param = {version, 5, remote};
            if (program.Process(&stream, &stream, &param) != PRC_OK ||
                stream.GetOutputSize() != expected.size() ||
                memcmp(stream.GetOutput(), expected.data(), expected.size())) return false;
        }
        return true;
    };
    expected.resize(4); // Empty export list.
    if (!verify()) return false;
    expected.clear();
    for (const std::string alias : {"/a", "/ab", "/abc", "/abcd"}) {
        program.Export(path.c_str(), alias.c_str());
        expected.insert(expected.end(), {0,0,0,1, 0,0,0,static_cast<unsigned char>(alias.size())});
        expected.insert(expected.end(), alias.begin(), alias.end());
        while (expected.size() % 4) expected.push_back(0);
        expected.insert(expected.end(), {0,0,0,1, 0,0,0,1, '*',0,0,0, 0,0,0,0});
    }
    expected.insert(expected.end(), 4, 0);
    return verify();
}

static bool mountPath(CMountProg &program, const char *path, bool expected, std::string *resolved = NULL,
                      unsigned char *handle = NULL)
{
    CSocketStream stream;
    unsigned int length = (unsigned int)strlen(path);
    unsigned char *input = stream.GetInput();
    input[0] = (unsigned char)(length >> 24); input[1] = (unsigned char)(length >> 16);
    input[2] = (unsigned char)(length >> 8); input[3] = (unsigned char)length;
    memcpy(input + 4, path, length);
    unsigned int padded = (length + 3) & ~3U;
    memset(input + 4 + length, 0, padded - length);
    stream.SetInputSize(4 + padded);
    char remote[] = "127.0.0.1";
    ProcessParam param = { 3, 1, remote };
    if (program.Process(&stream, &stream, &param) != PRC_OK || stream.GetOutputSize() < 4) return false;
    const unsigned char *output = stream.GetOutput();
    bool ok = output[0] == 0 && output[1] == 0 && output[2] == 0 && output[3] == 0;
    if (ok != expected) {
        printf("mount %s: expected %s, status %lu\n", path, expected ? "success" : "failure",
            (unsigned long)((output[0] << 24) | (output[1] << 16) | (output[2] << 8) | output[3]));
        return false;
    }
    if (ok && (resolved || handle)) {
        if (stream.GetOutputSize() < 8 + NFS3_FHSIZE) return false;
        if (handle) memcpy(handle, output + 8, NFS3_FHSIZE);
        if (!resolved) return true;
        bool found = GetFilePath(const_cast<unsigned char *>(output + 8), *resolved);
        if (!found) printf("mount %s: returned handle did not resolve\n", path);
        return found;
    }
    return true;
}

#ifdef WINNFSD_MOUNT_TEST
static thread_local std::function<void()> beforeResolve;

void NfsTestBeforeResolve(const std::string &)
{
    if (beforeResolve) beforeResolve();
}
#endif

static bool checkMountRecords(const std::string &root, const std::string &other)
{
    CMountProg program;
    if (!program.Export(root.c_str(), "/one") || !program.Export(root.c_str(), "/two")) return false;
    auto call = [&](unsigned version, unsigned proc, std::string client, const std::string &path) {
        CSocketStream stream;
        if (proc == 1 || proc == 3) {
            const auto size = static_cast<unsigned>(path.size());
            auto *input = stream.GetInput();
            const unsigned padded = (size + 3) & ~3u;
            memset(input, 0, 4 + padded);
            input[3] = static_cast<unsigned char>(size);
            memcpy(input + 4, path.data(), size);
            stream.SetInputSize(4 + padded);
        }
        ProcessParam param = {version, proc, &client[0]};
        if (program.Process(&stream, &stream, &param) != PRC_OK) return false;
        if (proc == 1) return stream.GetOutputSize() == (version == 1 ? 36u : 76u);
        return stream.GetOutputSize() == 0;
    };
    const std::string a = "127.0.0.1", b = "127.0.0.2";
#ifdef WINNFSD_MOUNT_TEST
    // Keep an MNT request suspended while other requests use different
    // streams, clients and protocol versions on the same program instance.
    if (!call(1, 1, b, "/two")) return false;
    const auto paths = root + "\\concurrent-exports.txt";
    {
        std::ofstream out(paths);
        out << other << " > /one\n" << other << " > /three\n";
    }
    std::promise<void> blocked, release;
    auto ready = blocked.get_future(), resume = release.get_future();
    bool mounted = false, resumed = false;
    std::string original, added;
    std::thread slow([&] {
        bool first = true;
        beforeResolve = [&] {
            if (!first) return;
            first = false;
            blocked.set_value();
            resumed = resume.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        };
        mounted = mountPath(program, "/one", true, &original);
        beforeResolve = {};
    });
    auto dump = [&](bool empty) {
        CSocketStream stream;
        char remote[] = "127.0.0.2";
        ProcessParam param = {1, 2, remote};
        if (program.Process(&stream, &stream, &param) != PRC_OK) return false;
        const auto *out = stream.GetOutput();
        if (empty) return stream.GetOutputSize() == 4 && !memcmp(out, "\0\0\0\0", 4);
        return stream.GetOutputSize() == 32 && out[3] == 1 &&
               !memcmp(out + 8, b.data(), b.size()) && !memcmp(out + 24, "/two", 4);
    };
    // A concurrent refresh adds a new alias but cannot rebind the one in flight.
    const bool independent = ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready &&
        dump(false) && call(1, 3, b, "/two") && dump(true) &&
        program.SetPathFile(paths.c_str()) && program.Refresh() &&
        mountPath(program, "/three", true, &added) && call(3, 4, a, "") && dump(true);
    release.set_value();
    slow.join();
    if (!independent || !resumed || !mounted || original == added ||
        program.GetMounts() != CMountProg::Mounts{{a, "/one"}} ||
        !mountPath(program, "/one", true, &added) || added != original || !call(3, 4, a, "")) return false;
    puts("PASS MOUNT: DUMP, UMNT, refresh, independent MNT and UMNTALL during paused path resolution");
#endif
    const CMountProg::Mounts remaining = {{a, "/one"}, {b, "/one"}};
    if (!call(1, 1, a, "/one/") || !call(3, 1, a, "/one") ||
        !call(3, 1, a, "/two") || !call(3, 1, b, "/one") || program.GetMountNumber() != 3) return false;
    if (!call(3, 3, a, "/missing") || program.GetMountNumber() != 3 ||
        !call(1, 3, a, "/two/") || !call(3, 3, a, "/two") || program.GetMounts() != remaining ||
        !call(3, 4, a, "") || program.GetMountNumber() != 1 ||
        !call(1, 4, b, "") || program.GetMountNumber()) return false;
    for (unsigned i = 1; i <= 105; ++i)
        if (!call(3, 1, "192.0.2." + std::to_string(i), "/one")) return false;
    if (program.GetMountNumber() != 105) return false;
#ifdef WINNFSD_MOUNT_TEST
    if (!DeleteFileA(paths.c_str())) return false;
#endif
    puts("PASS mount records: client and path, duplicates, UMNT, UMNTALL and 105 clients");
    return true;
}

#ifdef WINNFSD_MOUNT_TEST
static unsigned pathFileReads;
void NfsTestPathFileRead() { ++pathFileReads; }
#endif

static bool checkPathFile(const std::string &root, const std::string &other)
{
    const auto file = root + "\\paths.txt";
    const auto pending = root + "\\pending";
    CMountProg program;
    {
        std::ofstream out(file);
        out << "# comment\n" << root << " > /first\n" << other << " > /../invalid\n";
        out << pending << " > /pending\n";
    }
    if (!program.SetPathFile(file.c_str()) || !program.Refresh() ||
        !mountPath(program, "/first", true) || !mountPath(program, "/added", false)) return false;
    if (!mountPath(program, "/pending", false) || !CreateDirectoryA(pending.c_str(), NULL) ||
        !mountPath(program, "/pending", true) || !RemoveDirectoryA(pending.c_str())) return false;
#ifdef WINNFSD_MOUNT_TEST
    if (pathFileReads != 1) return false;
#endif
    {
        std::ofstream out(file, std::ios::app);
        out << other << " > /added\n";
    }
    // MNT automatically refreshes the same file, without restarting the server.
    std::string resolved;
    if (!mountPath(program, "/added", true, &resolved) || resolved.find("-second") == std::string::npos ||
        !mountPath(program, "/first", true)) return false;
#ifdef WINNFSD_MOUNT_TEST
    if (pathFileReads != 2) return false;
#endif
    // Consecutive writes can fall in the same filesystem clock tick. Control
    // ChangeTime directly and verify what MNT will see after closing the writer.
    auto readStamp = [&](FILE_BASIC_INFO &info, LARGE_INTEGER &size) {
        HANDLE raw = CreateFileA(file.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (raw == INVALID_HANDLE_VALUE) return false;
        NfsFile reader(raw);
        return GetFileInformationByHandleEx(raw, FileBasicInfo, &info, sizeof(info)) &&
               GetFileSizeEx(raw, &size);
    };
    FILE_BASIC_INFO old;
    LARGE_INTEGER originalSize;
    if (!readStamp(old, originalSize)) return false;
    FILE_BASIC_INFO times = {};
    times.LastWriteTime = old.LastWriteTime;
    constexpr LONGLONG ticksPerSecond = 10000000;
    times.ChangeTime.QuadPart = old.ChangeTime.QuadPart - 2 * ticksPerSecond;
    auto rewrite = [&](const char *alias) {
        std::ofstream out(file);
        out << "# comment\n" << root << " > /first\n" << other << " > /../invalid\n";
        out << pending << " > /pending\n" << other << " > " << alias << '\n';
        out.close();
        if (!out) return false;
        HANDLE raw = CreateFileA(file.c_str(), FILE_WRITE_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (raw == INVALID_HANDLE_VALUE) return false;
        NfsFile writer(raw);
        if (!SetFileInformationByHandle(raw, FileBasicInfo, &times, sizeof(times))) {
            fprintf(stderr, "Cannot set path-file timestamps for %s (Windows %lu)\n", alias, GetLastError());
            return false;
        }
        writer.reset();
        FILE_BASIC_INFO actual;
        LARGE_INTEGER size;
        if (!readStamp(actual, size)) return false;
        if (size.QuadPart != originalSize.QuadPart ||
            actual.CreationTime.QuadPart != old.CreationTime.QuadPart ||
            actual.LastWriteTime.QuadPart != times.LastWriteTime.QuadPart ||
            actual.ChangeTime.QuadPart != times.ChangeTime.QuadPart) {
            fprintf(stderr, "Unexpected path-file stamp for %s (ChangeTime %lld, expected %lld)\n",
                    alias, actual.ChangeTime.QuadPart, times.ChangeTime.QuadPart);
            return false;
        }
        return true;
    };
    // Only ChangeTime differs. A normal MNT must see the new alias.
    if (!rewrite("/other") || !mountPath(program, "/other", true)) return false;
    // With all four fields unchanged, explicit refresh must still read the file.
    if (!rewrite("/force") || !mountPath(program, "/force", false) ||
        !program.Refresh() || !mountPath(program, "/force", true) || !DeleteFileA(file.c_str())) return false;
#ifdef WINNFSD_MOUNT_TEST
    if (pathFileReads != 4) return false;
#endif
    puts("PASS path file: reuse, delayed directory, ChangeTime-only reload and identical-stamp refresh");
    return true;
}

static bool checkMountOrder(CMountProg &program, const std::string &root, const char *alias,
                            bool parentFirst, bool separateExport = false)
{
    const std::string name = parentFirst ? "early" : "late";
    const auto child = root + "\\" + name;
    const auto leaf = child + "\\leaf";
    const auto mount = std::string(alias) + "/" + name;
    if (!CreateDirectoryA(child.c_str(), NULL) || !CreateDirectoryA(leaf.c_str(), NULL)) return false;
    unsigned char before[NFS3_FHSIZE], after[NFS3_FHSIZE], descendant[NFS3_FHSIZE];
    std::string parent, path;
    if (parentFirst && !mountPath(program, alias, true, &parent)) return false;
    if (separateExport) program.Export(child.c_str(), "/standalone");
    const auto initialMount = separateExport ? std::string("/standalone") : mount;
    if (!mountPath(program, initialMount.c_str(), true, nullptr, before) ||
        !mountPath(program, (initialMount + "/leaf").c_str(), true, nullptr, descendant) ||
        !mountPath(program, alias, true, &parent) ||
        !mountPath(program, mount.c_str(), true, nullptr, after)) return false;
    if (memcmp(before, after, sizeof(before))) {
        fprintf(stderr, "MOUNT returned a second handle for %s\n", mount.c_str());
        return false;
    }
    const auto moved = parent + "\\moved";
    const DWORD error = RenameDirectory((parent + "\\" + name).c_str(), moved.c_str());
    if (error) {
        fprintf(stderr, "MOUNT subtree rename failed with Windows error %lu\n", error);
        return false;
    }
    if (!GetFilePath(before, path) || path != moved ||
        !GetFilePath(descendant, path) || path != moved + "\\leaf") return false;
    return RemoveFolder((moved + "\\leaf").c_str()) == 0 && RemoveFolder(moved.c_str()) == 0;
}

int main()
{
    char cwd[MAX_PATH];
    if (!GetCurrentDirectoryA(MAX_PATH, cwd)) return 1;
    std::string prefix = std::string(cwd) + "\\build-codex\\mount-policy-" + std::to_string(GetCurrentProcessId());
    std::string first = prefix + "-first", second = prefix + "-second";
    if (!CreateDirectoryA(first.c_str(), NULL) || !CreateDirectoryA(second.c_str(), NULL)) return 2;
    if (!checkExports(first)) {
        puts("MOUNT EXPORT: unexpected list terminator or XDR padding");
        return 12;
    }
    puts("PASS MOUNT v1/v3 EXPORT: empty list and all four XDR padding lengths");
    if (!checkPathFile(first, second)) return 13;
    if (!checkMountRecords(first, second)) return 14;
    CMountProg program;
    char *driveRoot = program.FormatPath("D:/", FORMAT_PATH);
    char *unc = program.FormatPath("\\\\server\\share\\folder", FORMAT_PATH);
    char *extendedUnc = program.FormatPath("\\\\?\\UNC\\server\\share\\folder", FORMAT_PATH);
    bool formatsOk = driveRoot && std::string(driveRoot) == "\\\\?\\D:\\" &&
        unc && std::string(unc) == "\\\\server\\share\\folder" &&
        extendedUnc && std::string(extendedUnc) == "\\\\?\\UNC\\server\\share\\folder";
    free(driveRoot); free(unc); free(extendedUnc);
    if (!formatsOk) return 4;
    program.Export(first.c_str(), "/alpha");
    if (!checkMountOrder(program, first, "/alpha", false)) return 6;
    if (!checkMountOrder(program, first, "/alpha", true)) return 7;
    program.Export(second.c_str(), "/alpha/nested");
    if (!checkMountOrder(program, second, "/alpha/nested", false, true)) return 8;
    std::string localRoot(cwd, 2);
    localRoot += "/";
    program.Export(localRoot.c_str(), "/drive-root");
    std::string resolved;
    bool ok = mountPath(program, "/alpha/nested", true, &resolved) &&
        resolved.find("-second") != std::string::npos &&
        mountPath(program, "/alpha-other", false) &&
        mountPath(program, "/alpha/../outside", false) &&
        mountPath(program, "/drive-root", true, &resolved);
    if (!ok || resolved.empty() || resolved.back() != '\\') return 5;
    // Exercise a real direct child without writing to the drive root.
    const std::string firstComponent = std::string(cwd).substr(3, std::string(cwd).find('\\', 3) - 3);
    const std::string child = resolved + firstComponent;
    const std::string missing = resolved + "winnfsd-missing-" + std::to_string(GetCurrentProcessId());
    std::string mountedChild;
    ok = JoinNfsPath(resolved, firstComponent) == child &&
        JoinNfsPath(resolved, "*") == resolved + "*" &&
        IsNfsPathAllowed(missing.c_str(), true) && !IsNfsPathAllowed(missing.c_str()) &&
        mountPath(program, ("/drive-root/" + firstComponent).c_str(), true, &mountedChild) &&
        _stricmp(mountedChild.c_str(), child.c_str()) == 0;
    const char *uncRoot = getenv("WINNFSD_TEST_UNC_ROOT");
    if (uncRoot && *uncRoot) {
        program.Export(uncRoot, "/unc");
        ok = ok && mountPath(program, "/unc", true, &resolved) && IsNfsPathAllowed(resolved.c_str());
        std::string uncPath(uncRoot);
        if (uncPath.compare(0, 2, "\\\\") == 0 && uncPath.compare(0, 4, "\\\\?\\") != 0) {
            std::string extended = "\\\\?\\UNC\\" + uncPath.substr(2);
            program.Export(extended.c_str(), "/unc-extended");
            ok = ok && mountPath(program, "/unc-extended", true, &resolved) && IsNfsPathAllowed(resolved.c_str());
        }
    } else {
        puts("UNC mount integration skipped: set WINNFSD_TEST_UNC_ROOT to an accessible share directory");
    }
    RemoveDirectoryA(second.c_str());
    RemoveDirectoryA(first.c_str());
    if (!ok) return 3;
    puts("longest alias and mount path boundaries passed");
    return 0;
}
