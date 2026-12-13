# jmc3-fast

jmc3 里「下载 + 还原图片」这两步的**对照基准**：原版（OpenCV + 每请求新建 cpr session）vs 优化版
（直接 libjpeg/libwebp，零中间图；cpr 每线程一个 Session 走 keep-alive）。

代码是独立的两个可执行文件，不依赖 jmc3 的 Node 层，方便在 Windows 上用你们的 vcpkg 环境直接量。

## 优化点（与 jmc3 原实现逐条对应）

### 还原（`decodeImage` → `fast_restore`）

| 原版（OpenCV） | 优化版 |
| --- | --- |
| `cv::imread` 解码成 `Mat` | `WebPDecodeRGBInto` / `jpeg_read_scanlines` 解到**可复用**的缓冲区 |
| 再 `new` 一张白底 `CV_8UC3` 整图 | **不建中间图**：按目标分段顺序把源行直接喂给编码器 |
| `srcSegment.copyTo(dstROI)` 全图拷贝 | 无拷贝，行指针直接来自解码缓冲 |
| `cv::imwrite` 默认 Q95 | `jpeg_mem_dest` + 一次 `fwrite`（同样 Q95、同样 `optimize_coding=FALSE`） |
| 每张图 malloc/free 两个 6MB 缓冲 | 每线程一份缓冲，跨图复用 |
| Botan 算 MD5 | tinycrypto（0.6 µs/次，可忽略，主要是甩掉 Botan/OpenSSL 依赖） |

### 下载（`download` → `fast_download`）

| 原版 | 优化版 |
| --- | --- |
| 每次 `cpr::Get` 新建 session → **每张图一次 TCP/TLS 握手** | 每线程一个 `cpr::Session`，连接复用 |
| 失败后 `sleep` 线性重试 | （本基准里未展开，见下） |
| 直接写目标文件 | 写 `.part` 再 `rename` 原子落盘 |

## 实测（4 核 i3-3110M / glibc 2.38，数据来自 jmc3 的 1225458）

### 还原：1080×1800，jpeg 输入 355 张

| 线程 | OpenCV | 优化版 | 提升 |
| --- | --- | --- | --- |
| 1 | 20.85 s（58.7 ms/张） | 16.98 s（47.8 ms/张） | 1.23x |
| 4 | 8.43 s（23.7 ms/张） | **5.91 s（16.6 ms/张）** | **1.43x** |

### 还原：webp 输入 100 张（生产路径）

| 线程 | OpenCV | 优化版 | 提升 |
| --- | --- | --- | --- |
| 1 | 6.46 s（64.6 ms/张） | 4.59 s（45.9 ms/张） | 1.41x |
| 4 | 2.95 s（29.5 ms/张） | **1.70 s（17.0 ms/张）** | **1.74x** |

### 下载：355 张 / 209 MB，本地 keep-alive 服务器，16 线程

| | 建立连接数 | 耗时 | 吞吐 |
| --- | --- | --- | --- |
| 原版（每次新建 session） | **355** | 3.93 s | 90 张/s |
| 优化版（复用 session） | **16** | **2.50 s** | **142 张/s** |

localhost 上 RTT≈0 都有 1.57x；真实网络 + TLS 握手的话差距只会更大。

## 怎么跑

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH=<有 cpr 的 vcpkg 前缀>
cmake --build build --parallel

# 还原：<输入目录> <输出目录> <线程数> [限制张数] [aid]
./build/fast_restore <图像目录> out 4

# 下载：先起一个 keep-alive 服务器
python3 bench/serve.py <文件目录> 18901 &
ls <文件目录> > bench/list.txt
./build/fast_download http://127.0.0.1:18901 bench/list.txt dl 16 fast
./build/fast_download http://127.0.0.1:18901 bench/list.txt dl 16 original
```

## 两个值得注意的点

1. **确保 libjpeg 开了 SIMD**。缺 `nasm` 时 libjpeg-turbo 会静默退化成纯 C，解码/编码慢 2~3 倍
   （我在 Linux 上就踩到了，正在修）。Windows 上可以查：`dumpbin /symbols opencv_imgcodecs*.lib | findstr jsimd`，
   或用本仓库的 `fast_restore` 跑一遍看每张多少毫秒。
2. **不要用 libvips 替 OpenCV 来提速**：同一条管线上实测 libvips 更慢（webp 输入慢 67%），
   因为瓶颈是编解码而不是像素搬运。libvips 的价值在内存占用和格式覆盖，不在这个场景的吞吐。
