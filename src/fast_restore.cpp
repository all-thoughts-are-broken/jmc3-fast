// 极致优化版「还原」：webp/jpeg -> 分段重排 -> jpeg
//
// 与原版的差别：
//   1. 不做整图二次分配（原版 new 一张白底 Mat 再 copyTo），分段行直接从解码缓冲喂给编码器
//   2. 每个线程复用解码缓冲，避免每张图 malloc/free 6MB
//   3. 一次喂多行（jpeg_write_scanlines 批量），libjpeg 内部走 iMCU 行流水线
//   4. 输出走内存缓冲（jpeg_mem_dest）再一次 write，避免小文件多次 flush
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <filesystem>
#include <algorithm>
#include <jpeglib.h>
#include <webp/decode.h>

#define TINYCRYPTO_IMPLEMENTATION
#include "/root/xxx/tinycrypto/tinycrypto.h"

namespace fs = std::filesystem;

static int countSegments(int aid, const std::string &filename) {
    fs::path p(filename);
    if (aid < 220980) return 0;
    if (aid < 268850) return 10;
    int x = (aid < 421926) ? 10 : 8;
    char key[64];
    std::snprintf(key, sizeof key, "%d%s", aid, p.stem().string().c_str());
    char hex[TC_MD5_DIGEST_SIZE * 2 + 1];
    tc_md5_hex(key, std::strlen(key), hex);
    int num = static_cast<int>(hex[TC_MD5_DIGEST_SIZE * 2 - 1]);
    return (num % x) * 2 + 2;
}

struct Band { int top; int height; };

static std::vector<Band> computeBands(int height, int segments) {
    std::vector<Band> bands;
    if (segments <= 0) return bands;
    int segH = height / segments, rem = height % segments;
    for (int i = 0; i < segments; i++) {
        int h = segH + (i == 0 ? rem : 0);
        int top = height - ((i + 1) * segH + rem);
        if (top < 0) top = 0;
        bands.push_back({top, h});
    }
    return bands;
}

// 每线程一份，跨图复用
struct Ctx {
    std::vector<unsigned char> src;      // 解码结果 RGB
    std::vector<unsigned char> out;      // 编码输出
    std::vector<unsigned char> filebuf;  // 输入文件内容
    std::vector<JSAMPROW> rows;
    std::vector<unsigned char> jpeg_row; // 供 jpeg 解码使用
};

static bool readFile(const std::string &path, std::vector<unsigned char> &buf) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n <= 0) { std::fclose(f); return false; }
    buf.resize(static_cast<size_t>(n));
    size_t got = std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    return got == buf.size();
}

static bool decodeWebp(Ctx &ctx, int &w, int &h) {
    if (!WebPGetInfo(ctx.filebuf.data(), ctx.filebuf.size(), &w, &h)) return false;
    ctx.src.resize(static_cast<size_t>(w) * h * 3);
    uint8_t *p = WebPDecodeRGBInto(ctx.filebuf.data(), ctx.filebuf.size(),
                                   ctx.src.data(), static_cast<size_t>(w) * h * 3,
                                   w * 3);
    return p != nullptr;
}

static bool decodeJpeg(Ctx &ctx, int &w, int &h) {
    jpeg_decompress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, ctx.filebuf.data(), static_cast<unsigned long>(ctx.filebuf.size()));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) { jpeg_destroy_decompress(&cinfo); return false; }
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);
    w = static_cast<int>(cinfo.output_width);
    h = static_cast<int>(cinfo.output_height);
    if (cinfo.output_components != 3) { jpeg_destroy_decompress(&cinfo); return false; }
    ctx.src.resize(static_cast<size_t>(w) * h * 3);
    size_t stride = static_cast<size_t>(w) * 3;
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = ctx.src.data() + stride * cinfo.output_scanline;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

static bool encodeJpeg(Ctx &ctx, const std::string &outPath,
                       int w, int h, const std::vector<Band> &bands) {
    jpeg_compress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    unsigned char *mem = nullptr;
    unsigned long memSize = 0;
    jpeg_mem_dest(&cinfo, &mem, &memSize);

    cinfo.image_width = static_cast<JDIMENSION>(w);
    cinfo.image_height = static_cast<JDIMENSION>(h);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 95, TRUE);
    cinfo.optimize_coding = FALSE;   // 与 cv::imwrite 默认一致，最快
    if (std::getenv("FAST_DCT_IFAST")) cinfo.dct_method = JDCT_IFAST;   // 更快，但编码质量略降
    if (std::getenv("FAST_OPTIMIZE")) cinfo.optimize_coding = TRUE;
    jpeg_start_compress(&cinfo, TRUE);

    const size_t stride = static_cast<size_t>(w) * 3;
    // 按目标顺序整段喂：每段内部行是连续的，一次调用交给 libjpeg 一整段
    for (const auto &b : bands) {
        const unsigned char *base = ctx.src.data() + stride * static_cast<size_t>(b.top);
        int remaining = b.height;
        while (remaining > 0) {
            ctx.rows.clear();
            for (int r = 0; r < remaining; r++)
                ctx.rows.push_back(const_cast<JSAMPROW>(base + stride * static_cast<size_t>(r)));
            JDIMENSION n = jpeg_write_scanlines(&cinfo, ctx.rows.data(),
                                                static_cast<JDIMENSION>(remaining));
            if (n == 0) { jpeg_destroy_compress(&cinfo); std::free(mem); return false; }
            base += stride * n;
            remaining -= static_cast<int>(n);
        }
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    FILE *f = std::fopen(outPath.c_str(), "wb");
    bool ok = false;
    if (f) {
        ok = std::fwrite(mem, 1, memSize, f) == memSize;
        std::fclose(f);
    }
    std::free(mem);
    return ok;
}

static bool restore(Ctx &ctx, int aid, const std::string &in, const std::string &out, int segments) {
    if (!readFile(in, ctx.filebuf)) return false;
    const bool isWebp = in.size() > 5 && in.compare(in.size() - 5, 5, ".webp") == 0;
    int w = 0, h = 0;
    if (isWebp ? !decodeWebp(ctx, w, h) : !decodeJpeg(ctx, w, h)) return false;

    std::vector<Band> bands = computeBands(h, segments);
    if (bands.empty()) bands.push_back({0, h});   // 不分段：整图直出
    return encodeJpeg(ctx, out, w, h, bands);
}

int main(int argc, char **argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: %s <dir> <outdir> <threads> [limit] [aid]\n", argv[0]); return 2; }
    const std::string dir = argv[1], outdir = argv[2];
    const int threads = std::atoi(argv[3]);
    const int limit = (argc > 4) ? std::atoi(argv[4]) : 0;
    const int aid = (argc > 5) ? std::atoi(argv[5]) : 1225458;
    fs::create_directories(outdir);

    std::vector<std::string> files;
    for (auto &e : fs::directory_iterator(dir)) if (e.is_regular_file()) files.push_back(e.path().string());
    std::sort(files.begin(), files.end());
    if (limit > 0 && (int) files.size() > limit) files.resize(limit);

    std::atomic<size_t> next{0};
    std::atomic<int> ok{0}, fail{0};

    auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; t++) {
        pool.emplace_back([&]() {
            Ctx ctx;
            for (;;) {
                size_t i = next.fetch_add(1);
                if (i >= files.size()) break;
                const std::string &in = files[i];
                std::string name = fs::path(in).filename().string();
                auto dot = name.find_last_of('.');
                if (dot != std::string::npos) name.resize(dot);
                std::string out = outdir + "/" + name + ".jpeg";
                if (restore(ctx, aid, in, out, countSegments(aid, in))) ok++; else fail++;
            }
        });
    }
    for (auto &th : pool) th.join();
    auto t1 = std::chrono::steady_clock::now();

    double sec = std::chrono::duration<double>(t1 - t0).count();
    std::printf("fast   threads=%d n=%zu ok=%d fail=%d  total=%.2fs  per=%.1fms\n",
                threads, files.size(), ok.load(), fail.load(), sec,
                sec * 1000.0 / (double) files.size());
    return 0;
}
