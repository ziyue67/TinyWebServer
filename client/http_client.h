/* 客户端用的极简 HTTP 工具（header-only）
 * dl_client 与 ul_client 原本各自实现了一份 parseUrl / connectTo / readHeader，
 * 各约 120 行。这里抽成公共头，两边共用。
 * 全部函数用 inline：头文件被多个 .cpp 包含也不会产生重复符号。
 * 只依赖 POSIX socket，不引第三方库。
 * 定位：只够干这两件事——发一个 GET/POST、读一个响应。
 * 不做 chunked 编码、不做重定向跟随、不做 HTTPS。
 */

#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <cctype>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <unistd.h>
#include <cerrno>
using namespace std;

namespace httpc
{

    struct Url
    {
        string host; // ip地址
        int port;    // 端口号
        string path; // 请求路径 含前导 '/'，可带查询串
        Url() : port(80) {}
    };

    struct Response
    {
        Response() : status(0), contentLength(-1), rangeStart(-1),
                     rangeEnd(-1), total(-1), acceptRanges(false) {}
        int status;              // 200 / 206 / 302 / 0（其他）
        long long contentLength; // -1 表示未知
        long long rangeStart;    // 0 表示无 Range
        long long rangeEnd;      // 0 表示无 Range
        long long total;         // 0 表示无 Content-Range
        bool acceptRanges;       // true 表示支持 Range
        string carry;            // 读完头部时多读到的正文
    };
    // 去掉首尾空白
    inline string trimCopy(const string &text)
    {
        string::size_type b = text.find_first_not_of(" \t");
        string::size_type e = text.find_last_not_of(" \t\r");
        if (b == string::npos)
            return "";
        return text.substr(b, e - b + 1);
    }
    // http://host[:port][/path] → Url
    inline bool parseUrl(const string &url, Url &out) // 解析 URL
    {
        string rest = url;
        if (rest.rfind("http://", 0) == 0) // 以 http:// 开头
        {
            rest = rest.substr(7);
        }
        else if (rest.rfind("https://", 0) == 0) // 以 https:// 开头
        {
            printf("暂不支持 https\n");
            return false;
        }

        string::size_type slash = rest.find('/');                                 // 找到第一个 '/'，分 host[:port] 和 path
        string hostPort = (slash == string::npos) ? rest : rest.substr(0, slash); // host[:port]
        out.path = (slash == string::npos) ? "/" : rest.substr(slash);            // path

        string::size_type colon = hostPort.find(':'); // 找到第一个 ':'，分 host 和 port
        if (colon == string::npos)                    // 没有指定端口号
        {
            out.host = hostPort;
            out.port = 80;
        }
        else // 指定了端口号
        {
            out.host = hostPort.substr(0, colon);
            out.port = atoi(hostPort.substr(colon + 1).c_str());
        }
        if (out.host.empty()) // host 为空，说明 URL 不合法
        {
            return false;
        }
        if (out.port <= 0 || out.port > 65535) // 端口号不合法
        {
            out.port = 80;
        }
        return true;
    }

    // 建立一条阻塞连接；失败时 err 里带回原因
    inline int connectTo(const Url &url, string &err)
    {                                                       // 连接到 url.host:url.port，返回 socket fd
        struct addrinfo hints;                              // addrinfo 结构体用于指定 getaddrinfo 的参数
        memset(&hints, 0, sizeof(hints));                   // 初始化为 0
        hints.ai_family = AF_UNSPEC;                        // IPv4 或 IPv6
        hints.ai_socktype = SOCK_STREAM;                    // TCP
        char portStr[16];                                   // 端口号字符串
        snprintf(portStr, sizeof(portStr), "%d", url.port); // 将端口号转换为字符串

        struct addrinfo *res = nullptr; // getaddrinfo 返回的结果链表
        if (getaddrinfo(url.host.c_str(), portStr, &hints, &res) != 0)
        { // getaddrinfo 失败
            err = "域名解析失败";
            return -1;
        }

        int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol); // 创建 socket 套接字
        if (fd < 0)
        {
            freeaddrinfo(res);
            err = "创建socket套接字失败";
            return -1;
        }

        if (connect(fd, res->ai_addr, res->ai_addrlen) != 0)
        { // connect 失败
            freeaddrinfo(res);
            close(fd);
            err = "连接失败";
            return -1;
        }
        freeaddrinfo(res); // 释放 addrinfo 结构体链表
        return fd;         // 返回 socket fd
    }
    // 发满 len 字节，处理短写与 EINTR
    inline bool sendAll(int fd, const char *buf, size_t len)
    {
        size_t sent = 0; // 已发送的字节数
        while (sent < len)
        { // 循环直到发送完所有字节
            // 发送数据，MSG_NOSIGNAL 防止 SIGPIPE 信号
            ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0)
            {
                if (errno == EINTR) // 被信号中断，继续发送
                    continue;
                return false; // 其他错误，发送失败
            }
            sent += n; // 累加已发送的字节数
        }
        return true;
    }

    // "bytes 0-99/1000" → rangeStart/rangeEnd/total
    inline void parseContentRange(const std::string &value, Response &resp)
    {
        string v = value; // 复制一份，后面要修改
        if (v.rfind("bytes ", 0) == 0)
        {
            v = v.substr(5); // 去掉前缀 "bytes "
        }
        v = trimCopy(v);                      // 去掉首尾空白
        string::size_type dash = v.find('-'); // 找到 '-'，分 rangeStart 和 rangeEnd/total
        if (dash == string::npos)
            return;
        string::size_type slash = v.find('/'); // 找到 '/'，分 rangeEnd

        resp.rangeStart = atoll(v.substr(0, dash).c_str()); // rangeStart
        if (slash != string::npos)
        {
            resp.rangeEnd = atoll(v.substr(dash + 1, slash - dash - 1).c_str()); // rangeEnd
            std::string totalStr = trimCopy(v.substr(slash + 1));                // total
            if (totalStr != "*")
            {
                resp.total = atoll(totalStr.c_str()); // total
            }
            else
            {
                resp.rangeEnd = atoll(v.substr(dash + 1).c_str()); // rangeEnd
            }
        }
    }
    // 解析单行响应头
    inline void parseHeaderLine(const std::string &line, Response &resp)
    {
        string::size_type colon = line.find(':'); // 找到 ':'，分 header name 和 value
        if (colon == string::npos)
        {
            return; // 没有 ':'，不是合法的 header 行
        }
        string key = trimCopy(line.substr(0, colon));    // header name
        string value = trimCopy(line.substr(colon + 1)); // header value
        for (size_t i = 0; i < key.size(); ++i)
        {
            key[i] = (char)tolower((unsigned char)key[i]); // 转为小写
        }
        if (key == "content-length")
        {
            resp.contentLength = atoll(value.c_str()); // content-length
        }
        else if (key == "accept-ranges")
        {
            resp.acceptRanges = (value.find("bytes") != string::npos); // accept-ranges
        }
        else if (key == "content-range")
        {
            parseContentRange(value, resp); // content-range
        }
    }
    // 读到空行，解析状态行与所有头部，多读的正文进 resp.carry
    inline bool readResponseHeader(int fd, Response &resp)
    {
        string buf;     // 读到的头部数据
        char tmp[4096]; // 临时缓冲区
        const string kSep = "\r\n\r\n";
        while (buf.find(kSep) == string::npos)
        { // 读到空行
            ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0)
            {
                return false; // 读失败或连接关闭
            }
            buf.append(tmp, (size_t)n); // 追加到 buf
            if (buf.size() > 64 * 1024)
            { // 头部过大，防止恶意攻击
                return false;
            }
        }
        string::size_type pos = buf.find(kSep);                                      // 找到空行位置
        string head = buf.substr(0, pos);                                            // 头部内容
        resp.carry = buf.substr(pos + kSep.size());                                  // 多读到的正文
        string::size_type eol = head.find("\r\n");                                   // 找到第一行结束位置
        string statusLine = (eol == std::string::npos) ? head : head.substr(0, eol); // 状态行
        if (statusLine.find(" 206") != std::string::npos)                            // 206 Partial Content
        {
            resp.status = 206;
        }
        else if (statusLine.find(" 200") != std::string::npos) // 200 OK
        {
            resp.status = 200;
        }
        else if (statusLine.find(" 302") != std::string::npos)
        { // 302 Found
            resp.status = 302;
        }
        else
        {
            resp.status = 0; // 其他状态码
        }
        string::size_type begin = (eol == std::string::npos) ? head.size() : eol + 2; // 下一行开始位置
        while (begin < head.size())
        {
            string::size_type end = head.find("\r\n", begin); // 找到下一行结束位置
            string line = (end == std::string::npos)
                              ? head.substr(begin)
                              : head.substr(begin, end - begin); // 当前行
            parseHeaderLine(line, resp);                         // 解析当前行
            if (end == std::string::npos)
            { //  没有更多行了
                break;
            }
            begin = end + 2; // 下一行开始位置
        }
        return true;
    }
    // 按 Content-Length 把正文读满
    // 服务端回的是 keep-alive，不会主动关连接，所以不能读到 EOF 为止
    inline bool readBodyByLength(int fd, Response &resp, std::string &body)
    {
        body = resp.carry; // 先把多读到的正文放进 body
        if (resp.contentLength < 0)
        {
            // 没有长度信息，只能读到关闭为止
            char tmp[4096];
            while (true)
            {
                ssize_t n = recv(fd, tmp, sizeof(tmp), 0); // 读数据
                if (n <= 0)
                {
                    break; // 读失败或连接关闭
                }
                if (n < 0) // 读失败
                {
                    if (errno == EINTR) // 被信号中断，继续读
                    {
                        continue;
                    }
                    return false;
                }
                body.append(tmp, (size_t)n); // 追加到 body
            }
            return true;
        }
        while ((long long)body.size() < resp.contentLength)
        { // 读到指定长度
            char tmp[4096];
            ssize_t n = recv(fd, tmp, sizeof(tmp), 0); // 读数据
            if (n <= 0)                                // 读失败或连接关闭
            {
                return false;
            }
            body.append(tmp, (size_t)n); // 追加到 body
        }
        if ((long long)body.size() > resp.contentLength)
        {                                    // 读多了，截断
            body.resize(resp.contentLength); // 截断多余的字节
        }
        return true; // 读满/截断完成（原来漏了这行：-O0 下编译器在函数尾补 ud2，客户端直接 SIGILL）
    }
    // 发一个 GET，useRange 为 true 时带上 Range 头
    inline bool sendGetRequest(int fd, const Url &url, bool useRange,
                               long long start, long long end)
    {
        char buf[512]; // 请求头缓冲区
        int n = 0;     // snprintf 返回写入的字符数，不包括终止符
        if (useRange)
        { // 判断是否使用 Range 头
            n = snprintf(buf, sizeof(buf),
                         "GET %s HTTP/1.1\r\n"
                         "Host: %s:%d\r\n"
                         "Range: bytes=%lld-%lld\r\n"
                         "Connection: close\r\n\r\n",
                         url.path.c_str(), url.host.c_str(), url.port, start, end);
        }
        else
        {
            n = snprintf(buf, sizeof(buf),
                         "GET %s HTTP/1.1\r\n"
                         "Host: %s:%d\r\n"
                         "Connection: close\r\n\r\n",
                         url.path.c_str(), url.host.c_str(), url.port);
        }
        if (n < 0 || n >= (int)sizeof(buf))
        { // snprintf 出错或缓冲区不够大
            return false;
        }
        return sendAll(fd, buf, (size_t)n); // 发送请求头
    }
    // 发一个 POST，path 自带查询串，data/len 是原始正文
    inline bool sendPostRequest(int fd, const Url &url, const std::string &path,
                                const char *data, size_t len)
    { // 发送 POST 请求
        std::string head = "POST " + path + " HTTP/1.1\r\n"
                                            "Host: " +
                           url.host + ":" + std::to_string(url.port) + "\r\n"
                                                                       "Content-Type: application/octet-stream\r\n"
                                                                       "Content-Length: " +
                           std::to_string(len) + "\r\n"
                                                 "Connection: close\r\n\r\n";
        if (!sendAll(fd, head.c_str(), head.size()))
        { // 发送请求头失败
            return false;
        }
        if (len > 0 && !sendAll(fd, data, len)) // 发送请求正文失败
        {
            return false;
        }
        return true;
    }
}
#endif // HTTP_CLIENT_H