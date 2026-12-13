/* 功能：多线程分段下载客户端
 *
 * 用法：
 *     ./dl_client <url> <输出文件> [线程数]
 *     例：./dl_client http://127.0.0.1:10086/download/big.bin out.bin 4
 *
 * 原理：
 * 1：先发一个 "Range: bytes=0-0" 探测请求，从 206 响应的 Content-Range 里拿到总长度；
 * 2：按线程数把文件切成等长的片，每个线程一条独立连接、发各自的 Range 请求；
 * 3：各线程用 pwrite 写到输出文件的对应偏移，所以互不干扰；
 * 4：主线程每 200ms 打印一次进度，全部完成后 fsync 落盘。
 *
 * 依赖服务端的 206 支持（见 event/myevent.cpp 的 download 分支）。
 * 服务端若不支持 Range，会自动退回单线程整份下载。
 *
 * HTTP 基础（URL 解析、连接、读响应头）见 client/http_client.h，与 ul_client 共用。
 */

#include "http_client.h"
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <fcntl.h>

namespace
{

    // 分段下载的每个片段
    struct Chunk
    {
        long long start; // 起始字节偏移
        long long end;   // 结束字节偏移
    };
    void usage(const char *prog)
    // 打印用法
    {
        printf("用法：%s <url> <输出文件> [线程数]\n", prog);
        printf("  例：%s http://127.0.0.1:10086/download/a.bin out.bin 4\n", prog);
    }
    // 下载一个分片，直接 pwrite 到输出文件的对应偏移
    bool downloadChunk(const httpc::Url &url, const Chunk &chunk, bool useRange,
                       int outFd, std::atomic<long long> &done, std::string &err)
    // 下载一个分片，直接 pwrite 到输出文件的对应偏移
    {
        int fd = httpc::connectTo(url, err); // 连接到服务器
        if (fd < 0)
        {
            return false; // 连接失败
        }
        // 发 GET 请求，带上 Range 头
        if (!httpc::sendGetRequest(fd, url, useRange, chunk.start, chunk.end))
        {
            err = "发送 GET 请求失败";
            close(fd);
            return false; // 发送 GET 请求失败
        }
        httpc::Response resp; // HTTP 响应
        if (!httpc::readResponseHeader(fd, resp))
        {
            err = "读取响应头失败";
            close(fd);
            return false; // 读取响应头失败
        }
        if (useRange && resp.status != 206)
        {
            close(fd);
            err = "服务端没有返回 206";
            return false; // 服务端没有返回 206
        }
        if (!useRange && resp.status != 200)
        {
            close(fd);
            err = "服务端没有返回 200";
            return false; // 服务端没有返回 200
        }
        long long offset = chunk.start; // 当前写入输出文件的偏移
        char buf[64 * 1024];
        // 读完头部时可能已经带了一段正文
        if (!resp.carry.empty())
        {
            // 写入多读到的正文
            ssize_t w = pwrite(outFd, resp.carry.data(), resp.carry.size(), (off_t)offset);
            if (w != (ssize_t)resp.carry.size())
            { // 写入失败
                close(fd);
                err = "写入失败";
                return false;
            }
            offset += w; // 更新已完成字节数
            done += w;   // 更新已完成字节数
        }
        while (offset <= chunk.end)
        {
            size_t want = sizeof(buf);
            long long left = chunk.end - offset + 1;
            if ((long long)want > left)
            {
                want = (size_t)left; // 最后一次读可能不满 buf
            }
            ssize_t n = recv(fd, buf, want, 0); // 读数据
            if (n < 0)
            {
                break; // 读失败
            }
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue; // 被信号中断，继续读
                }
                close(fd);
                err = "读取数据失败";
                return false; // 读取数据失败
            }

            ssize_t w = pwrite(outFd, buf, (size_t)n, (off_t)offset); // 写入输出文件
            if (w != n)
            { // 写入失败
                close(fd);
                err = "写入输出文件失败";
                return false; // 写入输出文件失败
            }
            offset += w; // 更新已完成字节数
            done += w;   // 更新已完成字节数
        }
        close(fd);                   // 关闭连接
        if (offset != chunk.end + 1) // 读写的总字节数不等于预期的分片大小
        {
            err = "分片不完整";
            return false;
        }
        return true; // 下载成功
    }
}

int main(int argc, char *argv[])
{
    if (argc < 3)
    {                   // 参数不足
        usage(argv[0]); // 打印用法
        return 1;       // 退出
    }
    const string urlStr = argv[1];                // URL
    const string outPath = argv[2];               // 输出文件
    int threads = (argc > 3) ? atoi(argv[3]) : 4; // 线程数，默认 4
    if (threads < 1)
        threads = 1;
    if (threads > 32)
        threads = 32;                  // 限制线程数在 1~32 之间
    httpc::Url url;                    // 解析 URL
    if (!httpc::parseUrl(urlStr, url)) // 解析 URL 合法不
    {
        printf("URL 不合法：%s\n", urlStr.c_str());
        return 1; // URL 不合法
    }
    // 1：探测总大小与是否支持 Range
    printf("探测 %s ...\n", urlStr.c_str());
    httpc::Response probe;               // 探测响应
    bool useRange = false;               // 是否使用 Range 下载
    string err;                          // 错误信息
    int fd = httpc::connectTo(url, err); // 连接到服务器
    if (fd < 0)
    {
        printf("连接失败：%s\n", err.c_str());
        return 1; // 连接失败
    }
    if (httpc::sendGetRequest(fd, url, true, 0, 0) &&
        httpc::readResponseHeader(fd, probe))
    // 发送探测请求成功，读取响应头成功
    {
        useRange = (probe.status == 206 && probe.total > 0);
        // 只有 206 响应且 Content-Range 有效，才使用 Range 下载
    }
    close(fd);                                                      // 关闭连接
    long long total = useRange ? probe.total : probe.contentLength; // 获取总大小
    if (total <= 0)                                                 // 判断总大小是否有效
    {
        printf("无法确定文件大小(status=%d, len=%lld)\n", probe.status, probe.contentLength);
        return 1; // 无法获取文件大小
    }
    if (!useRange) // 如果不支持 Range，强制单线程下载
    {
        printf("服务端未返回 206，退回单线程整份下载\n");
        threads = 1;
    }
    printf("文件大小 %lld 字节，%d 个线程%s\n", total, threads,
           useRange ? "，分段下载" : ""); // 打印文件大小和线程数
    // 2：建输出文件并先占满尺寸，避免多线程写时大小反复变化
    int outFd = open(outPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (outFd < 0) // 打开输出文件失败
    {
        printf("创建输出文件失败：%s\n", outPath.c_str());
        return 1; // 创建输出文件失败
    }
    if (ftruncate(outFd, total) != 0)
    { // 预先设置文件大小
        printf("设置输出文件大小失败：%s\n", outPath.c_str());
        close(outFd);
        return 1; // 设置输出文件大小失败
    }
    // 3：切分片
    vector<Chunk> chunks;            // 分片列表
    long long per = total / threads; // 每个线程下载的字节数
    if (per <= 0)
        per = total; // 如果总大小小于线程数，则每个线程下载整个文件
    for (int i = 0; i < threads; ++i)
    {
        Chunk c;
        c.start = (long long)i * per; // 计算每个分片的起始位置
        c.end = (i == threads - 1) ? (total - 1)
                                   : (c.start + per - 1); // 最后一个分片的结束位置为总大小-1
        if (c.start > c.end)
        {
            break; // 如果起始位置大于结束位置，说明没有更多分片了
        }
        chunks.push_back(c); // 添加分片到列表
    }
    // 4：并发下载
    std::atomic<long long> done(0);                    // 已完成字节数
    std::atomic<int> failed(0);                        // 失败线程数
    auto beginTime = std::chrono::steady_clock::now(); // 记录开始时间
    std::vector<std::thread> pool;                     // 线程列表
    for (size_t i = 0; i < chunks.size(); ++i)         // 遍历每个分片
    {
        pool.emplace_back([&, i]() { // 创建线程，下载分片
            string chunkErr;         // 下载分片失败的错误信息
            if (!downloadChunk(url, chunks[i], useRange, outFd, done, chunkErr))
            {
                // 下载分片失败，打印错误信息并增加失败计数
                printf("线程 %zu 下载失败：%s\n", i, chunkErr.c_str());
                failed++; // 增加失败线程数
            }
        });
    }
    // 5：进度
    while (done.load() < total && failed.load() == 0)
    {
        auto now = std::chrono::steady_clock::now(); // 获取当前时间
        // 计算已用时间（秒）
        double sec = std::chrono::duration<double>(now - beginTime).count();
        // 计算已完成百分比
        double pct = (double)done.load() / (double)total * 100.0;
        // 计算下载速度（MB/s）
        double speed = (sec > 0.01) ? (done.load() / 1024.0 / 1024.0) / sec : 0.0;
        // 打印进度信息
        printf("\r%.1f%%   %lld/%lld    %.2f MB/s      ", pct, (long long)done.load(), total, speed);
        fflush(stdout); // 刷新输出缓冲区
        // 每 200ms 更新一次进度
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    for(size_t i = 0; i < pool.size(); ++i)
    {
        pool[i].join(); // 等待所有线程完成
    }
    fsync(outFd); // 确保数据落盘
    close(outFd); // 关闭输出文件
    if(failed.load() > 0)
    {
        // 打印失败线程数，提示文件不完整
        printf("\n有 %d 个分片失败，文件不完整\n", failed.load());
        return 2;
    }
    printf("\n完成：%s ，共 %lld 字节\n", outPath.c_str(), total);
    return 0;
}
