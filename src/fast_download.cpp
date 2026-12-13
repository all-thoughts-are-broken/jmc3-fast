// 下载对比：original = 每次 cpr::Get 新建 session（现状）；fast = 每线程复用一个 Session（keep-alive）
#include <cpr/cpr.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>

namespace fs = std::filesystem;

int main(int argc, char **argv) {
    if (argc < 6) {
        std::fprintf(stderr, "usage: %s <base-url> <list-file> <outdir> <threads> <original|fast>\n", argv[0]);
        return 2;
    }
    const std::string base = argv[1], listFile = argv[2], outdir = argv[3];
    const int threads = std::atoi(argv[4]);
    const bool fastMode = std::string(argv[5]) == "fast";
    fs::create_directories(outdir);

    std::vector<std::string> names;
    {
        FILE *f = std::fopen(listFile.c_str(), "r");
        if (!f) return 1;
        char buf[512];
        while (std::fgets(buf, sizeof buf, f)) {
            std::string s(buf);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            if (!s.empty()) names.push_back(s);
        }
        std::fclose(f);
    }

    std::atomic<size_t> next{0};
    std::atomic<int> ok{0}, fail{0};
    std::atomic<long long> bytes{0};

    auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; t++) {
        pool.emplace_back([&]() {
            cpr::Session session;          // 只在 fast 模式复用
            session.SetOption(cpr::Timeout{30000});
            session.SetOption(cpr::Header{{"User-Agent", "bench"}});
            for (;;) {
                size_t i = next.fetch_add(1);
                if (i >= names.size()) break;
                const std::string url = base + "/" + names[i];
                cpr::Response r;
                if (fastMode) {
                    session.SetOption(cpr::Url{url});
                    r = session.Get();
                } else {
                    r = cpr::Get(cpr::Url{url}, cpr::Timeout{30000});   // 每次新 session
                }
                if (r.status_code != 200 || r.text.empty()) { fail++; continue; }
                const std::string tmp = outdir + "/" + names[i] + ".part";
                FILE *f = std::fopen(tmp.c_str(), "wb");
                if (!f) { fail++; continue; }
                std::fwrite(r.text.data(), 1, r.text.size(), f);
                std::fclose(f);
                std::error_code ec;
                fs::rename(tmp, outdir + "/" + names[i], ec);
                bytes += static_cast<long long>(r.text.size());
                ok++;
            }
        });
    }
    for (auto &th : pool) th.join();
    auto t1 = std::chrono::steady_clock::now();

    double sec = std::chrono::duration<double>(t1 - t0).count();
    std::printf("%-8s threads=%2d n=%zu ok=%d fail=%d  %.2fs  %.1f 张/s  %.1f MB/s\n",
                fastMode ? "fast" : "original", threads, names.size(), ok.load(), fail.load(),
                sec, names.size() / sec, bytes.load() / 1e6 / sec);
    return 0;
}
