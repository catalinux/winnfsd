// Direct handlers, with per-thread measurements compiled only for this target.
#define main storage_main
#include "../nfs_storage_test.cpp"
#undef main
#include "profile.h"
#include <atomic>

thread_local profile::Sample profile::sample;
using profile::sample;

static double percentile(std::vector<double> &values, size_t pct)
{
    CHECK(!values.empty());
    std::sort(values.begin(), values.end());
    return values[(values.size() * pct + 99) / 100 - 1];
}

static void metadata()
{
    constexpr unsigned count = 128;
    const auto fixed = root + "\\fixed";
    save(fixed, "DATA", 4);
    auto file = lookup("fixed");
    auto access = [&](const char *label, Bytes object, unsigned bits) {
        word(object, bits);
        sample = {};
        std::vector<double> times;
        unsigned grant = 0;
        for (unsigned i = 0; i < count; ++i) {
            profile::Timer timer;
            const auto response = request(4, object, 0);
            times.push_back(timer.lap());
            const auto mask = get(response, 92);
            CHECK(!(mask & ~bits) && (!i || mask == grant));
            grant = mask;
        }
        printf("ACCESS %s n=%u requested=%02x granted=%02x plan=%08lx combined=%u fallback=%u "
               "initial_error=%lu p50_us=%.2f p95_us=%.2f p99_us=%.2f\n", label, count,
               bits, grant, sample.mask, sample.combined, sample.fallback, sample.error,
               percentile(times, 50), percentile(times, 95), percentile(times, 99));
        CHECK(sample.combined == count);
    };
    access("file", file, 0x3d);
    access("directory", directory, 0x1f);
    {
        NfsFile held(CreateFileA(fixed.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        CHECK(held.get() != INVALID_HANDLE_VALUE);
        access("shared", file, 0x3d);
    }
    // Measure a fixed, unrelated GETATTR alone and against a LOOKUP stream.
    for (unsigned clients : {1u, 2u}) {
        for (std::string mode : {"existing", "insert", "replace"}) {
            std::vector<std::string> names;
            for (unsigned i = 0; i < count; ++i) {
                names.push_back(mode + std::to_string(clients) + "-" + std::to_string(i));
                const auto path = root + "\\" + names.back();
                save(path, "old", 3);
                if (mode != "insert") lookup(names.back().c_str());
                if (mode == "replace") {
                    save(path + ".new", "current", 7);
                    CHECK(MoveFileExA((path + ".new").c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
                }
            }
            std::vector<double> attrs, times;
            std::atomic<bool> stop{false}, ready{false};
            auto reader = [&] {
                do {
                    profile::Timer timer;
                    auto reply = request(1, file, 0);
                    attrs.push_back(timer.lap());
                    CHECK(get64(reply, 24) == 4);
                    ready = true;
                } while (clients == 1 ? attrs.size() < count : !stop.load());
            };
            std::thread concurrent;
            if (clients == 1) reader();
            else {
                concurrent = std::thread(reader);
                while (!ready) std::this_thread::yield();
            }
            sample = {};
            for (const auto &name : names) {
                const auto arg = entry(name.c_str());
                profile::Timer timer;
                const auto response = request(3, arg, 0);
                times.push_back(timer.lap());
                CHECK(get64(response, 8 + NFS3_FHSIZE + 24) == (mode == "replace" ? 7 : 3));
            }
            stop = true;
            if (concurrent.joinable()) concurrent.join();
            printf("LOOKUP %s clients=%u n=%u conflicts=%u mean_us parent=%.2f name=%.2f child=%.2f "
                   "refresh=%.2f wait=%.2f hold=%.2f reopen=%.2f p95_us=%.2f GETATTR_n=%zu GETATTR_p95_us=%.2f\n",
                   mode.c_str(), clients, count, sample.conflicts, sample.parent/count, sample.name/count,
                   sample.child/count, sample.refresh/count, sample.wait/count, sample.hold/count,
                   sample.reopen/count, percentile(times, 95), attrs.size(), percentile(attrs, 95));
            CHECK(sample.conflicts == (mode == "replace" ? count : 0));
            for (const auto &name : names) CHECK(DeleteFileA((root + "\\" + name).c_str()));
        }
    }
    CHECK(DeleteFileA(fixed.c_str()));
}

static void directories()
{
    constexpr unsigned readers = 9, files = 2050;
    Bytes dirs[readers];
    DirectoryPage cursors[readers], tails[readers];
    auto path = [](unsigned i) { return root + "\\late-" + std::to_string(i); };
    for (unsigned i = 0; i < readers; ++i) {
        CHECK(CreateDirectoryA(path(i).c_str(), nullptr));
        for (unsigned j = 0; j < files; ++j) save(path(i) + "\\" + std::to_string(j), "", 0);
        dirs[i] = handle(path(i));
        auto first = readPage(16, {}, 4096, 0, 0, dirs[i]);
        cursors[i] = {2048, first.verifier};
        tails[i] = readPage(16, cursors[i], 4096, 0, 0, dirs[i]);
        CHECK(tails[i].eof && tails[i].entries.size() == files + 2 - 2048);
    }

    // Deterministically exhaust the prefix budget every 1,024 entries.
    // Only the server budget uses the test clock. Elapsed time is real.
    slowDirectory = true;
    for (unsigned proc : {16u, 17u}) for (unsigned n : {1u, 8u, 9u}) {
        CNFS3Prog cold;
        cold.SetLogOn(false);
        sample = {};
        directoryScans = 0;
        unsigned retries = 0, names = 0, bytes = 0;
        profile::Timer timer;
        auto retry = [&](unsigned i) {
            readPage(proc, cursors[i], 4096, 4096, 10008, dirs[i], cold);
            ++retries;
        };
        auto finish = [&](unsigned i) {
            const auto page = readPage(proc, cursors[i], 4096, 4096, 0, dirs[i], cold);
            CHECK(page.eof && page.entries.size() == tails[i].entries.size());
            for (size_t j = 0; j < page.entries.size(); ++j) {
                CHECK(page.entries[j].name == tails[i].entries[j].name);
                CHECK(page.entries[j].cookie == 2049 + j);
            }
            names += static_cast<unsigned>(page.entries.size());
            bytes += lastPageBytes;
        };
        for (unsigned i = 0; i < n; ++i) retry(i);
        for (unsigned i = 0; i < (std::min)(8u, n); ++i) finish(i);
        if (n == 9) { retry(8); finish(8); }
        const auto elapsed = timer.lap();
        CHECK(directoryScans == n * (files + 2));
        printf("%s readers=%u scanned=%u names=%u opens=%u pages=%u success_bytes=%u JUKEBOX=%u ms=%.2f\n",
               proc == 16 ? "READDIR" : "READDIRPLUS", n, directoryScans, names, sample.opens,
               n, bytes, retries, elapsed / 1000);
    }
    slowDirectory = false;
    for (unsigned i = 0; i < readers; ++i) {
        for (unsigned j = 0; j < files; ++j)
            CHECK(DeleteFileA((path(i) + "\\" + std::to_string(j)).c_str()));
        CHECK(RemoveDirectoryA(path(i).c_str()));
    }
}

static void writes()
{
    constexpr unsigned count = 128;
    for (unsigned size : {4096u, 32768u}) for (unsigned clients : {1u, 2u}) {
        std::string paths[2], expected[2];
        Bytes files[2];
        std::vector<double> latency[2];
        profile::Sample samples[2];
        std::thread workers[2];
        std::atomic<unsigned> ready{0};
        std::atomic<bool> start{false};
        for (unsigned i = 0; i < clients; ++i) {
            paths[i] = root + "\\writer-" + std::to_string(i);
            save(paths[i], "", 0);
            files[i] = handle(paths[i]);
            for (unsigned j = 0; j < count; ++j)
                expected[i].append(size, static_cast<char>(i * count + j));
            latency[i].reserve(count);
        }
        const auto verifier = commit(files[0], 0);
        for (unsigned i = 0; i < clients; ++i) {
            workers[i] = std::thread([&, i] {
                ++ready;
                while (!start) std::this_thread::yield();
                for (unsigned j = 0; j < count; ++j) {
                    const unsigned offset = j * size;
                    profile::Timer timer;
                    auto reply = writeRequest(files[i], 2, 0, size, offset, expected[i].data() + offset, size);
                    latency[i].push_back(timer.lap());
                    CHECK(writeVerifier(reply, size) == verifier);
                }
                CHECK(flushes == count);
                samples[i] = sample;
            });
        }
        while (ready != clients) std::this_thread::yield();
        profile::Timer batch;
        start = true;
        for (unsigned i = 0; i < clients; ++i) workers[i].join();
        const auto elapsed = batch.lap();
        std::vector<double> times;
        double write = 0, flush = 0;
        for (unsigned i = 0; i < clients; ++i) {
            CHECK(commit(files[i], 0) == verifier);
            FILE *file = fopen(paths[i].c_str(), "rb");
            std::vector<char> actual(expected[i].size());
            CHECK(file && fread(actual.data(), 1, actual.size(), file) == actual.size());
            CHECK(fgetc(file) == EOF && !ferror(file) && fclose(file) == 0);
            CHECK(std::equal(actual.begin(), actual.end(), expected[i].begin()));
            CHECK(DeleteFileA(paths[i].c_str()));
            times.insert(times.end(), latency[i].begin(), latency[i].end());
            write += samples[i].write;
            flush += samples[i].flush;
        }
        const unsigned n = clients * count;
        printf("WRITE size=%u clients=%u n=%u errors=0 MiB/s=%.2f write_mean_us=%.2f flush_mean_us=%.2f "
               "p50_us=%.2f p95_us=%.2f p99_us=%.2f\n", size, clients, n,
               size * n * 1e6 / elapsed / 1048576, write/n, flush/n,
               percentile(times, 50), percentile(times, 95), percentile(times, 99));
    }
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "metadata") && strcmp(argv[1], "directories") &&
                      strcmp(argv[1], "writes"))) return 2;
    program.SetLogOn(false);
    char cwd[MAX_PATH];
    const DWORD length = GetCurrentDirectoryA(MAX_PATH, cwd);
    CHECK(length && length < MAX_PATH);
    const char *unc = getenv("WINNFSD_TEST_UNC_ROOT");
    if (unc) {
        CHECK(!strncmp(unc, "\\\\", 2) && strncmp(unc, "\\\\?\\", 4));
        root = std::string("\\\\?\\UNC\\") + (unc + 2);
    } else root = std::string("\\\\?\\") + cwd;
    root += "\\profile-" + std::to_string(GetCurrentProcessId());
    CHECK(CreateDirectoryA(root.c_str(), nullptr));
    RegisterNfsExportRoot(root.c_str());
    directory = handle(root);
    if (!strcmp(argv[1], "metadata")) metadata();
    else if (!strcmp(argv[1], "directories")) directories();
    else writes();
    CHECK(RemoveDirectoryA(root.c_str()));
}
