#define main storage_main
#include "../nfs_storage_test.cpp"
#undef main
#include <chrono>
int main(int argc, char **argv)
{
    const bool accessOnly = argc == 2 && !strcmp(argv[1], "--access");
    if (argc != 1 && !accessOnly) {
        fprintf(stderr, "Usage: perf-meta [--access]\n");
        return 2;
    }
    program.SetLogOn(false);
    char cwd[MAX_PATH];
    const DWORD length = GetCurrentDirectoryA(MAX_PATH, cwd);
    CHECK(length && length < MAX_PATH);
    root = std::string("\\\\?\\") + cwd + "\\perf-meta-" + std::to_string(GetCurrentProcessId());
    CHECK(CreateDirectoryA(root.c_str(), NULL));
    RegisterNfsExportRoot(root.c_str());
    directory = handle(root);
    std::vector<std::string> paths;
    std::vector<Bytes> args[7];
    for (int i = 0; i < 256; ++i)
    {
        auto name = "Autoloaded-Class-" + std::to_string(i) + ".php";
        paths.push_back(root + "\\" + name);
        save(paths.back(), std::string(3072, 'x').data(), 3072);
        auto h = lookup(name.c_str());
        args[1].push_back(h);
        args[3].push_back(entry(name.c_str()));
        auto access = h;
        word(access, 1);
        args[4].push_back(access);
        word(h, 0);
        word(h, 0);
        word(h, 4096);
        args[6].push_back(h);
    }
    CSocketStream stream;
    char remote[] = "127.0.0.1";
    auto measure = [&](unsigned proc, const std::vector<Bytes> &requests, const char *label)
    {
        ProcessParam param = {3, proc, remote};
        unsigned grant = 0;
        const unsigned count = static_cast<unsigned>(requests.size());
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 2048; ++i)
        {
            const auto &arg = requests[i % count];
            stream.Reset();
            memcpy(stream.GetInput(), arg.data(), arg.size());
            stream.SetInputSize((unsigned)arg.size());
            CHECK(program.Process(&stream, &stream, &param) == PRC_OK && stream.Good());
            CHECK(stream.GetOutputSize() >= 88 && !memcmp(stream.GetOutput(), "\0\0\0\0", 4));
            if (proc == 4) {
                CHECK(stream.GetOutputSize() == 96 && stream.GetOutput()[7] == 1);
                const auto *mask = stream.GetOutput() + 92;
                CHECK(!mask[0] && !mask[1] && !mask[2] && !(mask[3] & ~arg.back()));
                if (!i) grant = mask[3];
                CHECK(grant == mask[3]);
            }
            if (proc == 6)
                CHECK(stream.GetOutputSize() == 3176 && stream.GetOutput()[3175] == 'x');
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        const double mean = std::chrono::duration<double, std::micro>(elapsed).count() / 2048;
        if (label) printf("%s requested=%02x granted=%02x %.2f us\n", label,
                          unsigned(requests.front().back()), grant, mean);
        else printf("%u %.2f us\n", proc, mean);
    };
    if (accessOnly) {
        auto files = [&](const char *label, unsigned mask) {
            auto requests = args[1];
            for (auto &h : requests) word(h, mask);
            measure(4, requests, label);
        };
        files("none", 0);
        files("read", 1);
        files("file", 0x3d);
        auto dir = directory;
        word(dir, 0x1f);
        measure(4, {dir}, "directory");

        // Keep readers open outside the timed interval. The combined probe
        // cannot open for write/delete, so the server checks rights separately.
        std::vector<NfsFile> readers;
        for (const auto &path : paths) {
            HANDLE raw = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                     nullptr, OPEN_EXISTING, 0, nullptr);
            CHECK(raw != INVALID_HANDLE_VALUE);
            readers.emplace_back(raw);
        }
        files("shared", 0x3d);
    } else {
        for (unsigned proc : {1, 3, 4, 6}) measure(proc, args[proc], nullptr);
    }
    for (auto &p : paths)
        CHECK(DeleteFileA(p.c_str()));
    CHECK(RemoveDirectoryA(root.c_str()));
}
