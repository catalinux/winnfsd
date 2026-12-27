#define main storage_main
#include "../nfs_storage_test.cpp"
#undef main
#include <chrono>
#include <climits>
int main(int argc, char **argv)
{
    if (argc != 2 || !*argv[1] || strspn(argv[1], "0123456789") != strlen(argv[1]))
    {
        fprintf(stderr, "Usage: perf-tree <positive file count>\n");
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
    auto page = [&](unsigned cookie, unsigned high, unsigned low, unsigned status = 0) {
        Bytes args = dir;
        word(args, 0);
        word(args, cookie);
        word(args, high);
        word(args, low);
        word(args, 4096);
        return request(16, args, status);
    };
    for (int pass = 0; pass < 4; ++pass)
    {
        auto start = std::chrono::steady_clock::now();
        directoryScans = 0;
        unsigned cookie = 0, high = 0, low = 0;
        bool eof = false;
        std::vector<std::string> actual;
        for (unsigned pages = 0; !eof && pages < n + 2; ++pages)
        {
            const auto reply = page(cookie, high, low);
            size_t pos = 8 + (get(reply, 4) ? 84 : 0);
            high = get(reply, pos);
            low = get(reply, pos + 4);
            pos += 8;
            const unsigned before = cookie;
            while (get(reply, pos))
            {
                pos += 12; // presence and fileid
                const unsigned length = get(reply, pos);
                pos += 4;
                CHECK(length <= reply.size() - pos);
                const std::string name(reply.begin() + pos, reply.begin() + pos + length);
                if (name != "." && name != "..")
                    actual.push_back(name);
                pos += (length + 3) & ~3u;
                CHECK(get(reply, pos) == 0 && get(reply, pos + 4) == cookie + 1);
                cookie = get(reply, pos + 4);
                pos += 8;
            }
            eof = get(reply, pos + 4) != 0;
            CHECK(eof || cookie > before);
        }
        CHECK(eof);
        printf("%u files pass %d %.3f ms\n", n, pass,
               std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        std::sort(expected.begin(), expected.end());
        std::sort(actual.begin(), actual.end());
        CHECK(actual == expected);
    }
    for (const auto &name : expected)
        CHECK(DeleteFileA((path + "\\" + name).c_str()));
    CHECK(RemoveDirectoryA(path.c_str()));
    CHECK(RemoveDirectoryA(root.c_str()));
}
