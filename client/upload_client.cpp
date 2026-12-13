/* 功能：断点续传上传客户端（C++ 版）
 *
 * 用法：
 *     ./ul_client <url> <本地文件> [分片字节数] [重试次数]
 *     例：./ul_client http://127.0.0.1:10086 big.iso 1048576 3
 *
 * 相比 scripts/upload_resumable.sh 修掉的两个问题：
 *   1：不再依赖 bash / curl / dd，纯 POSIX，Linux 与 WSL 都能直接跑；
 *   2：每个分片独立重试（指数退避），某一片抖动不会让整个文件从头再传。
 *
 * 与服务端的约定（见 event/myevent.cpp 的 upload 分支）：
 *     GET  /upload/status?hash=xxx                     → 纯文本，返回已接收字节数
 *     POST /upload?hash=x&name=y&total=N&start=S       → 纯文本，以 "OK" 开头表示成功
 *
 * 服务端只接受连续分片（start 必须等于它已有的字节数），所以这里顺序发送，
 * 不存在并发写入同一文件的问题。
 *
 * HTTP 基础（URL 解析、连接、读响应）见 client/http_client.h，与 dl_client 共用。
 */
#include "http_client.h"
#include <vector>
#include <chrono>
#include <algorithm>

#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

namespace
{

    void usage(const char *prog) // 打印使用说明
    {
        printf("用法：%s <url> <本地文件> [分片字节数] [重试次数]\n", prog);
        printf("  例：%s http://127.0.0.1:10086 big.iso 1048576 3\n", prog);
    }

    // FNV-1a 64 位，把 "文件名-大小-内容抽样" 压成 16 位十六进制，
    // 服务端拿它当 .part 的文件名，所以同一文件重传会命中同一份断点。
    //
    // 为什么不再只算 name+size：同名同大小但内容不同（比如视频重编码后同名替换）
    // 会算出同一个 hash，服务端就把旧 .part 当成本文件已传的部分，
    // 续传拼出来的文件内容就是坏的。这里补上首/中/尾各 1MB 的内容抽样。
    std::string makeHash(int fd, const std::string &name, long long size)
    // FNV-1a 64 位哈希函数
    {
        // FNV-1a 64 位偏移量
        unsigned long long h = 1469598103934665603ULL;
        auto mix = [&h](const char *p, size_t n) { // FNV-1a 哈希混合函数
            for (size_t i = 0; i < n; ++i)
            {                             // 遍历输入数据
                h ^= (unsigned char)p[i]; // 异或当前字节
                h *= 1099511628211ULL;    // 乘以 FNV-1a 质数
            }
        };
        // 1：名字和大小先混进去
        mix(name.data(), name.size());
        char sz[32];                                          // 把 size 转成字符串
        int szLen = snprintf(sz, sizeof(sz), "-%lld-", size); // 转成字符串
        mix(sz, (size_t)szLen);                               // 混入大小字符串

        // 2：再抽首/中/尾各 1MB —— 1GB 视频重编码后这三段几乎必然不同
        const size_t kSample = 1u << 20; // 1MB
        vector<char> buf(kSample);       // 1MB 缓冲区
        long long offsets[3];            // 计算首/中/尾的偏移量
        offsets[0] = 0;                  // 首段偏移量为 0
        // 中段偏移量为文件中间减去 0.5MB
        offsets[1] = (size > (long long)kSample)
                         ? (size / 2 - (long long)kSample / 2)
                         : 0;
        // 尾段偏移量为文件末尾减去 1MB
        offsets[2] = (size > (long long)kSample)
                         ? (size - (long long)kSample)
                         : 0;
        for (int i = 0; i < 3; ++i)
        {
            if (offsets[i] < 0) // 文件小于 1MB，偏移量为负数，直接跳过
            {
                continue;
            }
            // 读取文件内容
            ssize_t got = pread(fd, buf.data(), kSample, (off_t)offsets[i]);
            if (got > 0)
            {
                mix(buf.data(), (size_t)got); // 混入读取到的内容
            }
        }
        char out[24];                             // 输出缓冲区
        snprintf(out, sizeof(out), "%016llx", h); // 输出 16 位
        return out;
    }
    // 文件名里可能有空格、中文、& 等，进 query 前必须百分号编码
    std::string urlEncode(const std::string &text)
    {
        static const char *kHex = "0123456789ABCDEF"; // 十六进制字符表
        string out;                                   // 输出字符串
        for (size_t i = 0; i < text.size(); ++i)
        {                                             // 遍历输入字符串
            unsigned char c = (unsigned char)text[i]; // 当前字符
            if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            {                           // 不需要编码的字符，直接添加到输出
                out.push_back((char)c); // 直接添加到输出
            }
            else // 需要编码的字符，进行百分号编码
            {
                out.push_back('%');                   // 添加百分号
                out.push_back(kHex[(c >> 4) & 0x0F]); // 添加高四位的十六进制字符
                out.push_back(kHex[c & 0x0F]);        // 添加低四位的十六进制字符
            }
        }
        return out; // 返回编码后的字符串
    }
    // 服务端记录的一段已收区间（闭区间）
    struct Range
    {
        long long start; // 起始字节位置
        long long end;   // 结束字节位置
    };
    // 查询已收到的区间；out 为空表示服务端一个字节都还没收到
    bool queryRanges(const httpc::Url &url, const std::string &hash,
                     std::vector<Range> &out, std::string &err)
    {
        out.clear();                         // 清空输出区间
        int fd = httpc::connectTo(url, err); // 连接到服务端
        if (fd < 0)
        {
            return false; // 连接失败，返回 false
        }
        // 构造 GET 请求
        string req = "GET /upload/status?hash=" + urlEncode(hash) + " HTTP/1.1\r\n"
                                                                    "Host: " +
                     url.host + ":" + std::to_string(url.port) + "\r\n"
                                                                 "Connection: close\r\n\r\n";

        if (!httpc::sendAll(fd, req.data(), req.size()))
        { // 判断 发送请求是否成功
            err = "发送请求失败";
            close(fd);
            return false; // 发送请求失败，返回 false
        }
        httpc::Response resp; // 读取响应
        if (!httpc::readResponseHeader(fd, resp))
        { // 判断 读取响应是否成功
            close(fd);
            err = "读取响应头失败";
            return false;
        }
        string body; // 读取响应体
        if (!httpc::readBodyByLength(fd, resp, body))
        { // 判断 读取响应体是否成功
            close(fd);
            err = "读取响应体失败";
            return false;
        }
        close(fd); // 关闭连接

        if (resp.status != 200)
        { // 判断 响应状态码是否为 200
            err = "查询进度返回 " + std::to_string(resp.status);
            return false;
        }

        // body 形如 "0-1048575,2097152-3145727"，空串表示从头开始
        string::size_type begin = 0; // 解析 body 中的区间字符串
        while (begin < body.size())
        {
            string::size_type comma = body.find(',', begin); // 查找下一个逗号
            // 取出一个区间字符串
            std::string one = (comma == std::string::npos)
                                  ? body.substr(begin)
                                  : body.substr(begin, comma - begin);

            string::size_type dash = one.find('-'); // 查找区间中的连字符

            if (dash != string::npos)
            {
                Range r;                                   // 解析区间字符串为 Range 对象
                r.start = std::stoll(one.substr(0, dash)); // 解析起始字节位置
                r.end = std::stoll(one.substr(dash + 1));  // 解析结束字节位置
                if (r.start >= 0 && r.start <= r.end)
                {                     // 判断区间是否合法
                    out.push_back(r); // 添加到输出区间列表
                }
            }
            if (comma == std::string::npos)
            { // 如果没有更多逗号，跳出循环
                break;
            }
            begin = comma + 1; // 更新 begin 为下一个区间的起始位置
        }
        return true; // 返回 true 表示查询成功
    }
    // 区间列表覆盖的总字节数
    long long coveredBytes(const std::vector<Range> &ranges)
    {
        long long sum = 0; // 累加已覆盖的字节数
        for (size_t i = 0; i < ranges.size(); ++i)
        {
            sum += (ranges[i].end - ranges[i].start + 1); // 累加每个区间的字节数
        }
        return sum; // 返回总字节数
    }
    // 把一段新区间并入本地列表：排序后把重叠/相邻的合并掉
    void mergeLocal(std::vector<Range> &ranges, long long start, long long end)
    {
        Range one;
        one.start = start;     // 创建新区间对象
        one.end = end;         // 设置结束字节位置
        ranges.push_back(one); // 添加到区间列表
        // 按起始字节位置排序
        sort(ranges.begin(), ranges.end(),
             [](const Range &a, const Range &b)
             { return a.start < b.start; });
        vector<Range> merged; // 创建合并后的区间列表
        for (size_t i = 0; i < ranges.size(); ++i)
        { // 遍历排序后的区间列表
            if (merged.empty() || ranges[i].start > merged.back().end + 1)
            {
                // 如果没有重叠，直接添加到合并后的列表
                merged.push_back(ranges[i]); // 如果没有重叠，直接添加
            }
            else if (ranges[i].end > merged.back().end)
            // 如果有重叠，更新合并后的结束字节位置
            {
                merged.back().end = ranges[i].end;
            }
        }
        ranges.swap(merged); // 用合并后的列表替换原来的列表
    }
    // 上传一个分片；服务端成功时返回 "OK ..."
    bool postChunk(const httpc::Url &url, const std::string &hash, const std::string &name,
                   long long total, long long start,
                   const char *data, size_t len,
                   std::string &body, std::string &err)
    {
        int fd = httpc::connectTo(url, err); // 连接到服务端
        if (fd < 0)
        {
            return false; // 连接失败，返回 false
        }
        // 构造 POST 请求
        string path = "/upload?hash=" + urlEncode(hash) +
                      "&name=" + urlEncode(name) +
                      "&total=" + std::to_string(total) +
                      "&start=" + std::to_string(start);

        if (!httpc::sendPostRequest(fd, url, path, data, len)) // 发送 POST 请求失败
        {
            close(fd);
            err = "发送分片数据失败";
            return false;
        }
        httpc::Response resp;                     // 读取响应
        if (!httpc::readResponseHeader(fd, resp)) // 读取响应头失败
        {
            close(fd);
            err = "读取响应头失败";
            return false;
        }
        if (!httpc::readBodyByLength(fd, resp, body)) // 读取响应体失败
        {
            close(fd);
            err = "读取响应体失败";
            return false;
        }
        close(fd);
        if (resp.status != 200) // 判断 响应状态码是否为 200
        {
            err = "服务端返回 " + std::to_string(resp.status);
            return false;
        }
        return true;
    }
    // 读本地文件的指定偏移，读满 len 字节（短读时继续读）
    bool readAt(int fd, long long offset, char *buf, size_t len)
    {
        size_t got = 0;   // 已读字节数
        while (got < len) // 读满 len 字节
        {
            ssize_t n = pread(fd, buf + got, len - got, (off_t)(offset + (long long)got)); // 读取文件指定偏移的内容
            if (n <= 0)                                                                    // 读失败或 EOF
            {
                if (n < 0 && errno == EINTR) // 被信号中断，继续读
                {
                    continue;
                }
                return false; // 读失败，返回 false
            }
            got += (size_t)n; // 累加已读字节数
        }
        return true; // 返回 true 表示读满 len 字节
    }
}

int main(int argc, char *argv[])
{

    if (argc < 3)
    {
        usage(argv[0]);
        return 1;
    }

    const string urlStr = argv[1];                               // 上传 URL
    const string filePath = argv[2];                             // 本地文件路径
    long long chunkSize = (argc > 3) ? atoll(argv[3]) : 1048576; // 默认 1MB
    int retries = (argc > 4) ? atoi(argv[4]) : 3;                // 默认重试 3 次
    if (chunkSize <= 0)                                          // 分片字节数必须大于 0
        chunkSize = 1048576;                                     // 默认 1MB
    if (chunkSize > 16LL * 1024 * 1024)                          // 分片字节数不能超过 16MB
        chunkSize = 16LL * 1024 * 1024;                          // 16MB
    if (retries < 0)                                             // 重试次数不能为负数
        retries = 0;                                             // 默认 0 次
    if (retries > 10)                                            // 重试次数不能超过 10
        retries = 10;                                            // 10 次
    httpc::Url url;                                              // 解析 URL
    if (!httpc::parseUrl(urlStr, url))
    { // 判断 URL 是否解析成功
        printf("URL 解析失败：%s\n", urlStr.c_str());
        return 1;
    }
    // 1：打开本地文件，取大小与文件名
    int localFd = open(filePath.c_str(), O_RDONLY); // 打开本地文件
    if (localFd < 0)                                // 判断文件是否打开成功
    {
        printf("打开本地文件失败：%s\n", filePath.c_str());
        return 1;
    }
    struct stat st;
    if (fstat(localFd, &st) != 0 || st.st_size <= 0) // 判断文件大小是否大于 0
    {
        printf("文件为空或无法读取大小\n");
        close(localFd);
        return 1;
    }
    long long total = (long long)st.st_size; // 文件总大小
    // 找到最后一个 '/'，取文件名
    string::size_type slash = filePath.find_last_of('/');
    // 文件名
    string name = (slash == std::string::npos)
                      ? filePath
                      : filePath.substr(slash + 1);
    // 计算文件哈希值
    string hash = makeHash(localFd, name, total);
    // 打印文件信息
    printf("文件：%s\n大小：%lld 字节\n标识：%s\n分片：%lld 字节，失败重试 %d 次\n",
           name.c_str(), total, hash.c_str(), chunkSize, retries);
    // 2：问服务端已经收到哪些区间
    string err;                               // 报错
    vector<Range> ranges;                     // 服务端已收到的区间列表
    if (!queryRanges(url, hash, ranges, err)) // 查询服务端已收到的区间失败
    {
        printf("查询进度失败：%s\n", err.c_str());
        close(localFd);
        return 1;
    }
    long long done = coveredBytes(ranges);
    if (done > total) // 服务端进度异常，按从头重传
    {
        printf("服务端进度异常（%lld > %lld），按从头重传\n", done, total);
        ranges.clear();
        done = 0;
    }
    // 打印服务端已收到的字节数和区间段数
    printf("服务端已有：%lld / %lld 字节，%zu 段%s\n",
           done, total, ranges.size(), done > 0 ? "（断点续传）" : "");
    // 3：准备缓冲
    vector<char> buf((size_t)chunkSize);
    auto beginTime = std::chrono::steady_clock::now(); // 记录开始时间
    long long failedAt = -1;                           // 记录失败的分片起始位置
    // 4：逐个空洞上传。空档可能不连续（服务端支持乱序写入），
    //    所以不能简单地"从 done 往后传"，要按区间找空档
    long long pos = 0;  // 当前上传位置
    while (pos < total) // 当上传位置小于文件总大小时
    {
        // 找到下一个空档的起始位置
        bool skipped = false; // 是否跳过了已上传的区间
        for (size_t i = 0; i < ranges.size(); ++i)
        { // 遍历服务端已收到的区间列表
            if (pos >= ranges[i].start && pos <= ranges[i].end)
            {
                // 如果当前上传位置在已上传的区间内，跳过该区间
                pos = ranges[i].end + 1; // 更新上传位置为该区间的结束位置 + 1
                skipped = true;          // 标记已跳过区间
                break;                   // 跳出循环，继续寻找下一个空档
            }
        }
        if (skipped)
            continue; // 如果跳过了已上传的区间，继续寻找下一个空档
        // 计算当前空档的结束位置
        if (pos >= total)
            break; // 如果上传位置超过文件总大小，跳出循环
        // 本片最多传到下一个已收区间的起点之前
        long long end = total - 1; // 默认结束位置为文件总大小 - 1
        for (size_t i = 0; i < ranges.size(); ++i)
        {
            if (ranges[i].start > pos)
            {
                end = ranges[i].start - 1; // 更新结束位置为下一个已收区间的起点 - 1
                break;                     // 找到下一个已收区间，跳出循环
            }
        }
        long long want = end - pos + 1; // 计算当前空档的字节数
        if (want > chunkSize)
        {
            want = chunkSize; // 如果空档字节数大于分片大小，限制为分片大小
        }
        if (!readAt(localFd, pos, &buf[0], (size_t)want)) // 读取本地文件失败
        {
            printf("\n读取本地文件失败，偏移 %lld\n", pos);
            close(localFd);
            return 1;
        }
        // 5：带重试的上传（每片独立重试，某一片抖动不会让整份从头再来）
        bool ok = false; // 标记上传是否成功
        string lastErr;  // 记录最后一次错误信息
        for (int attempt = 0; attempt <= retries; ++attempt)
        // 尝试上传分片，最多重试 retries 次
        {
            if(attempt > 0) // 如果是重试，打印重试信息
            {
                printf("\r分片 %lld 第 %d 次重试...            \n", pos, attempt);
                usleep(200 * 1000 * (useconds_t)attempt); // 指数退避，延迟 200ms * attempt
            }
            string body; // 响应体
            if (postChunk(url, hash, name, total, pos, &buf[0], (size_t)want, body, lastErr)){
                // 上传成功，更新已上传区间列表
                if(body.rfind("OK") == 0) // 如果响应体以 "OK" 开头，表示上传成功
                {
                    ok = true;  // 标记上传成功
                    break;
                }
                lastErr = "服务端拒绝：" + body; // 服务端拒绝上传，记录错误信息
            }
        }
        if (!ok)  // 上传失败，打印错误信息并记录失败位置
        {
            printf("\n分片 %lld 上传失败：%s\n", pos, lastErr.c_str()); //打印 错误信息
            failedAt = pos; // 记录失败的分片起始位置
            break;
        }
        mergeLocal(ranges, pos, pos + want - 1); // 合并已上传的区间
        done = coveredBytes(ranges); // 更新已上传的字节数
        pos +=want; // 更新上传位置

        auto now = std::chrono::steady_clock::now();
        double sec = std::chrono::duration<double>(now - beginTime).count(); // 计算已用时间
        double pct = (double)done / (double)total * 100.0; // 计算已上传百分比
        double speed = (sec > 0.01) ? (done / 1024.0 / 1024.0) / sec : 0.0; // 计算上传速度（MB/s）
        printf("\r%.1f%%   %lld/%lld    %.2f MB/s   %zu 段   ",
               pct, done, total, speed, ranges.size()); //打印 上传进度
        fflush(stdout);  //刷新输出缓冲区，确保进度信息立即显示
    }
    close(localFd); // 关闭本地文件描述符
    if (failedAt >= 0)   // 如果上传失败，打印失败位置提示用户重新执行程序
    {
        printf("\n中断于 %lld 字节处，重新执行本程序会从中断处继续\n", failedAt);
        return 2;
    }
    auto endTime = std::chrono::steady_clock::now();  // 记录结束时间
    double sec = std::chrono::duration<double>(endTime - beginTime).count(); // 计算总用时
    printf("\n上传完成，用时 %.1f 秒\n", sec); // 打印上传完成信息
    return 0;
}