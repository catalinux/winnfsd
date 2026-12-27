#define main storage_main
#include "../nfs_storage_test.cpp"
#undef main
#include <chrono>
int main()
{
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
    for (int proc : {1, 3, 4, 6})
    {
        ProcessParam param = {3, (unsigned)proc, remote};
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 2048; ++i)
        {
            const auto &arg = args[proc][i % 256];
            stream.Reset();
            memcpy(stream.GetInput(), arg.data(), arg.size());
            stream.SetInputSize((unsigned)arg.size());
            CHECK(program.Process(&stream, &stream, &param) == PRC_OK && stream.Good());
            CHECK(stream.GetOutputSize() >= 88 && !memcmp(stream.GetOutput(), "\0\0\0\0", 4));
            if (proc == 6)
                CHECK(stream.GetOutputSize() == 3176 && stream.GetOutput()[3175] == 'x');
        }
        printf("%d %.2f us\n", proc,
               std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() /
                   2048);
    }
    for (auto &p : paths)
        CHECK(DeleteFileA(p.c_str()));
    CHECK(RemoveDirectoryA(root.c_str()));
}
