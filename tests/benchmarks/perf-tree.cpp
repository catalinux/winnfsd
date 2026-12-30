#define main storage_main
#include "../nfs_storage_test.cpp"
#undef main
#include <chrono>
#include <climits>
int main(int argc, char **argv)
{
    const bool smallPage = argc == 3 && !strcmp(argv[2], "--plus-small");
    const bool plus = smallPage || (argc == 3 && !strcmp(argv[2], "--plus"));
    if ((!plus && argc != 2) || !*argv[1] || strspn(argv[1], "0123456789") != strlen(argv[1]))
    {
        fprintf(stderr, "Usage: perf-tree <positive file count> [--plus|--plus-small]\n");
        return 2;
    }
    const unsigned n = std::strtoul(argv[1], nullptr, 10);
    if (!n || n > UINT_MAX - 2)
    {
        fprintf(stderr, "Invalid file count\n");
        return 2;
    }
    program.SetLogOn(false);
    char cwd[MAX_PATH];
    const DWORD length = GetCurrentDirectoryA(MAX_PATH, cwd);
    CHECK(length && length < MAX_PATH);
    root = std::string("\\\\?\\") + cwd + "\\perf-tree-" + std::to_string(GetCurrentProcessId());
    CHECK(CreateDirectoryA(root.c_str(), NULL));
    RegisterNfsExportRoot(root.c_str());
    directory = handle(root);
    const std::string path = root + "\\window-pages";
    CHECK(CreateDirectoryA(path.c_str(), NULL));
    std::vector<std::string> expected;
    for (unsigned i = 0; i < n; ++i)
    {
        expected.push_back("entry-" + std::to_string(i));
        save(path + "\\" + expected.back(), "", 0);
    }

    const auto dir = lookup("window-pages");
    const unsigned budget = smallPage ? 256 : 4096;
    for (int pass = 0; pass < 4; ++pass)
    {
        auto start = std::chrono::steady_clock::now();
        directoryScans = pathResolutions = 0;
        unsigned pages = 0, handles = 0;
        DirectoryPage cursor;
        std::vector<std::string> actual;
        while (!cursor.eof)
        {
            CHECK(++pages <= n + 2);
            auto cookie = cursor.cookie;
            cursor = readPage(plus ? 17 : 16, cursor, 4096, budget, 0, dir);
            CHECK(cursor.eof || !cursor.entries.empty());
            for (const auto &item : cursor.entries)
            {
                CHECK(item.cookie == ++cookie);
                if (item.name == "." || item.name == "..") continue;
                CHECK(item.id);
                actual.push_back(item.name);
                if (!item.handle.empty()) ++handles;
            }
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        printf("%u files pass %d %.3f ms", n, pass,
               std::chrono::duration<double, std::milli>(elapsed).count());
        if (plus) printf(" PLUS maxcount=%u pages=%u handles=%u resolutions=%u",
                         budget, pages, handles, pathResolutions);
        puts("");
        std::sort(expected.begin(), expected.end());
        std::sort(actual.begin(), actual.end());
        CHECK(actual == expected);
    }
    for (const auto &name : expected)
        CHECK(DeleteFileA((path + "\\" + name).c_str()));
    CHECK(RemoveDirectoryA(path.c_str()));
    CHECK(RemoveDirectoryA(root.c_str()));
}
