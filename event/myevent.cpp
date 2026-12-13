#include "myevent.h"
#include <cstring>
#include <cctype>
#include <csignal>
#include <iterator>
#include <set>

#include "../http/http_util.h"
#include "../http/mime.h"
#include "../db/user_auth.h"
#include "../upload/upload_session.h"
#include "../utils/io.h"
#include "../utils/hash.h"
#include "../log/log.h"

// 静态成员初始化
// 请求状态映射表，键为文件描述符，值为对应的Request对象
FdStatusMap<Request> EventBase::requestStatus;
// 响应状态映射表，键为文件描述符，值为对应的Response对象
FdStatusMap<Response> EventBase::responseStatus;

// 校验请求中的文件名：禁止空名、绝对路径、以及包含 .. 的相对路径，
// 否则 /download/../xxx 或 /delete/../xxx 会穿越到项目目录之外（任意文件读取/删除）
// 说明：download/delete 两个分支改用了 http_util 里的 resolveUnderRoot（更严，
// 会逐段消解 . 与 ..），这个函数保留下来与远端的写法保持一致。

// 校验请求中的文件名：禁止空名、绝对路径、以及包含 .. 的相对路径，
// 否则 /download/../xxx 或 /delete/../xxx 会穿越到项目目录之外（任意文件读取/删除）
static bool isSafeFileName(const string &name)
{
    if (name.empty()) // 空名不安全
    {
        return false;
    }
    if (name[0] == '/') // 绝对路径不安全
    {
        return false;
    }
    if (name.find("..") != string::npos) // 包含 .. 的相对路径不安全
    {
        return false;
    }
    return true;
}

namespace
{
    // 全局定时器与默认空闲超时，由 WebServer 启动时注入
    TimerList *g_timerList = nullptr; // 定时器链表指针
    int g_idleTimeout = 60;           // 默认空闲超时（秒）
    // epoll 实例描述符，定时器回调关闭连接时需要用它摘除监控
    int g_epollFd = -1;
    // 极简会话表：登录成功后下发 token，进程重启即全部失效。
    // 扩展版把这块做成了独立模块（带有效期与定期清理），精简版压成一张表加三个短函数。
    std::mutex g_sessionMutex;                // 保护 g_sessions 的互斥量
    unordered_map<string, string> g_sessions; // token -> 用户名 映射表
    string createSession(const string &user)  // 创建一个新的会话，返回 token
    {
        string token = randomHex(16);                   // 生成随机 token
        std::lock_guard<std::mutex> lk(g_sessionMutex); // 保护 g_sessions
        g_sessions[token] = user;                       // 保存 token -> 用户名 映射
        return token;                                   // 返回 token
    }
    bool validateSession(const string &token, string &user)
    // 校验 token 是否有效，若有效则返回对应用户名
    {
        if (token.empty()) // token 为空直接返回 false
        {
            return false; // token 为空直接返回 false
        }
        std::lock_guard<std::mutex> lk(g_sessionMutex); // 保护 g_sessions
        auto it = g_sessions.find(token);               // 查找 token 对应的用户名
        if (it == g_sessions.end())                     // token 不存在，返回 false
        {
            return false; // token 不存在，返回 false
        }
        user = it->second; // token 有效，返回对应用户名
        return true;
    }
    void destroySession(const string &token) // 销毁指定 token 的会话
    {
        if (token.empty()) // token 为空直接返回
        {
            return;
        }
        std::lock_guard<std::mutex> lk(g_sessionMutex); // 保护 g_sessions
        g_sessions.erase(token);                        // 删除 token 对应的会话
    }
    // 把字节数格式化成 "1.2 MB" 这种，文件列表页显示用
    string humanSize(long long bytes) //
    {
        if (bytes < 1024) // 小于 1KB，直接显示字节数
        {
            return std::to_string(bytes) + " B"; // 小于 1KB，直接显示字节数
        }
        const char *units[] = {"KB", "MB", "GB", "TB"}; // 单位数组
        double value = (double)bytes / 1024.0;          // 转换为 KB
        int unit = 0;                                   // 单位索引，0 表示 KB
        while (value >= 1024.0 && unit < 3)             // 循环转换单位，直到小于 1024 或达到 TB
        {
            value /= 1024.0; // 转换为下一个单位
            ++unit;          // 单位索引加 1
        }
        char buf[32];                                              // 缓冲区，用于存储格式化后的字符串
        snprintf(buf, sizeof(buf), "%.1f %s", value, units[unit]); // 打印格式化字符串到缓冲区
        return buf;                                                // 返回格式化后的字符串
    }
    // 只替换第一处，用于填模板占位符；没有占位符就原样不动
    void replaceOnce(string &text, const string &from, const string &to)
    {                                            // 只替换第一处
        string::size_type pos = text.find(from); // 查找占位符位置
        if (pos != string::npos)
        {
            text.replace(pos, from.size(), to); // 替换占位符为实际值
        }
    }
    // 去掉首尾空白（含 \r，防 CRLF 模板）
    // 模板里的占位行几乎都带缩进，形如 "    <!--filelist_label-->",
    // 用精确比较永远匹配不上，会卡死在找占位行的循环里
    string trimCopy(const string &text) // 去掉首尾空白（含 \r，防 CRLF 模板）
    {
        string::size_type begin = text.find_first_not_of(" \t\r\n");
        // 如果全是空白，返回空串
        if (begin == string::npos)
        {
            return string();
        }
        // 找到最后一个非空白字符的位置
        string::size_type end = text.find_last_not_of(" \t\r\n");
        // 返回去掉首尾空白的子串
        return text.substr(begin, end - begin + 1);
    }
    // 取 URL 的第一段，例如 "/login" -> "login"
    string firstSegment(const string &path)
    {
        string::size_type begin = path.find_first_not_of('/'); // 去掉开头的斜杠
        // 如果没有非斜杠字符，返回空串
        if (begin == string::npos)
        {
            return "";
        }
        string::size_type end = path.find('/', begin); // 找到下一个斜杠的位置
        if (end == string::npos)                       // 如果没有下一个斜杠，返回从 begin 到末尾的子串
        {
            return path.substr(begin); // 返回从 begin 到末尾的子串
        }
        return path.substr(begin, end - begin); // 返回从 begin 到 end 的子串
    }
    // Range 解析结果
    enum RangeResult
    {
        RANGE_NONE, // 没带 Range，或格式不认识 —— 按整份发送
        RANGE_OK,   // 合法且可满足的区间
        RANGE_BAD   // 起点越界，按 RFC 应回 416
    };
    // 解析 "Range: bytes=start-end" / "bytes=start-" / "bytes=-suffix"
    // 只支持单区间，多区间（逗号分隔）当作不认识，回整份
    RangeResult parseRange(const string &header, long long total,
                           long long &start, long long &end)
    {
        if (header.empty() || total <= 0)
        {                      // 没带 Range，或总长度非法
            return RANGE_NONE; // 没带 Range，或总长度非法
        }
        if (header.rfind("bytes=", 0) != 0) // 不是以 "bytes=" 开头
        {
            return RANGE_NONE; // 不是以 "bytes=" 开头
        }
        if (header.find(',') != string::npos) // 多区间不支持
        {
            return RANGE_NONE; // 多区间不支持
        }
        string spec = header.substr(6);          // 去掉 "bytes=" 前缀
        string::size_type dash = spec.find('-'); // 查找 '-' 分隔符
        if (dash == string::npos)                // 没有 '-'，格式不认识
        {
            return RANGE_NONE; // 没有 '-'，格式不认识
        }
        string first = spec.substr(0, dash);   // 起始位置
        string second = spec.substr(dash + 1); // 结束位置或后缀长度
        // 去掉可能的空格
        while (!first.empty() && isspace((unsigned char)first[0])) // 去掉首部空格
            first.erase(0, 1);
        while (!first.empty() && isspace((unsigned char)first[first.size() - 1])) // 去掉尾部空格
            first.pop_back();
        while (!second.empty() && isspace((unsigned char)second[0])) // 去掉首部空格
            second.erase(0, 1);
        while (!second.empty() && isspace((unsigned char)second[second.size() - 1])) // 去掉尾部空格
            second.pop_back();
        // "bytes=-500"：取最后 500 字节
        if (first.empty()) // 如果起始位置为空，说明是后缀格式
        {
            if (second.empty()) // 如果后缀长度也为空，格式不认识
            {
                return RANGE_NONE; // 如果后缀长度也为空，格式不认识
            }
            long long suffix = atoll(second.c_str()); // 转换后缀长度为整数
            if (suffix <= 0)                          // 如果后缀长度小于等于 0，格式不认识
            {
                return RANGE_NONE; // 如果后缀长度小于等于 0，格式不认识
            }
            start = (suffix >= total) ? 0 : total - suffix; // 计算起始位置
            end = total - 1;                                // 计算结束位置
            return RANGE_OK;                                // 返回合法且可满足的区间
        }

        if (first.find_first_not_of("0123456789") != string::npos) // 如果起始位置包含非数字字符，格式不认识
        {
            return RANGE_NONE; // 如果起始位置包含非数字字符，格式不认识
        }
        start = atoll(first.c_str()); // 转换起始位置为整数
        if (start >= total)           // 如果起始位置大于等于总长度，返回 RANGE_BAD
        {
            return RANGE_BAD; // 如果起始位置大于等于总长度，返回 RANGE_BAD
        }
        if (second.empty()) // 判断 是否是 "bytes=start-" 格式
        {
            end = total - 1; // 如果是 "bytes=start-"，结束位置为总长度减 1
        }
        else
        {
            if (second.find_first_not_of("0123456789") != string::npos)
            // 如果结束位置包含非数字字符，格式不认识
            {
                return RANGE_NONE; // 包含非数字字符，格式不认识
            }
            end = atoll(second.c_str()); // 转换结束位置为整数
            if (end >= total)
            {
                end = total - 1; // 超出文件末尾按末尾算
            }
            if (end < start) // 如果结束位置小于起始位置，格式不认识
            {
                return RANGE_NONE; // 如果结束位置小于起始位置，格式不认识
            }
        }
        return RANGE_OK; // 返回合法且可满足的区间
    }
    // 从查询串里取参数，例如 "hash=abc&name=x&total=100&start=0"
    string queryValue(const string &query, const string &key)
    {
        string::size_type begin = 0; // 查询串的起始位置
        while (begin < query.size()) // 循环查找参数，直到查询串末尾
        {
            string::size_type amp = query.find('&', begin); // 查找下一个 '&' 分隔符
            string pair = (amp == string::npos)
                              ? query.substr(begin)
                              : query.substr(begin, amp - begin); // 获取当前参数对
            string::size_type eq = pair.find('=');                // 查找 '=' 分隔符
            if (eq != string::npos && pair.substr(0, eq) == key)  // 如果找到了指定的 key
            {
                return urlDecode(pair.substr(eq + 1), true); // 返回解码后的参数值
            }
            if (amp == string::npos) // 如果没有更多的参数，退出循环
            {
                break;
            }
            begin = amp + 1; // 更新起始位置，继续查找下一个参数
        }
        return ""; // 如果没有找到指定的 key，返回空字符串
    }
    // URL 里的查询串部分（不含 '?'）
    string queryPart(const string &url)
    {
        string::size_type q = url.find('?');                 // 查找 '?' 分隔符
        return (q == string::npos) ? "" : url.substr(q + 1); // 返回查询串部分（不含 '?'）
    }
    // 处理 application/x-www-form-urlencoded 提交（登录 / 注册）
    // 返回 true 表示已生成响应；false 表示请求体还没收全，需要继续等数据
    bool handleFormSubmit(int fd, Request &req, Response &resp)
    {
        (void)fd; // 未使用参数，避免编译器警告

        // 1：按 Content-Length 判断请求体是否完整
        if (req.contentLength > 0 && (long long)req.recvMsg.size() < req.contentLength)
        {
            return false; // 请求体还没收全，需要继续等数据
        }

        // 2：解析表单数据
        resp.bodyFileName = stripQuery(req.rquestResourse);                    // 去掉查询串，得到请求路径
        resp.sessionToken = cookieValue(req.msgHeader["Cookie"], "sessionid"); // 从 Cookie 里取 sessionid
        resp.authRequest = true;                                               // 标记这是一次登录/注册的提交请求

        // 注意：这里不能用 static，因为多个线程会共享同一个对象
        unordered_map<string, string> form = parseFormBody(req.recvMsg); // 解析表单数据
        req.recvMsg.clear();                                             // 表单已经解析完，原始数据没必要留着

        string opera = firstSegment(resp.bodyFileName); // 取请求路径的第一段，判断是登录还是注册
        string user = form["username"];                 // 取表单里的用户名
        string pass = form["password"];                 // 取表单里的密码
        string err;                                     // 用于保存错误信息

        if (opera == "register") // 如果是注册操作
        {
            string pass2 = form["password2"];    // 取表单里的确认密码
            if (!pass2.empty() && pass != pass2) // 如果确认密码不为空且与密码不一致
            {
                resp.authOk = false;                   // 注册失败
                resp.authMsg = "两次输入的密码不一致"; // 注册失败提示
            }
            else
            {
                resp.authOk = UserAuth::instance().registerUser(user, pass, err); // 调用 UserAuth 注册用户
                resp.authMsg = resp.authOk ? "注册成功，请登录" : err;            // 注册成功提示或错误信息
            }
            resp.authUser = user; // 保存注册的用户名
        }
        else if (opera == "login") // 如果是登录操作
        {
            resp.authOk = UserAuth::instance().checkUser(user, pass, err); // 调用 UserAuth 检查用户名和密码
            resp.authUser = user;                                          // 保存登录的用户名
            if (resp.authOk)                                               // 登录成功
            {
                std::string token = createSession(user); // 创建一个新的会话，返回 token
                if (!token.empty())                      // 如果 token 不为空，设置 Set-Cookie 响应头
                {
                    resp.setCookie = "sessionid=" + token + "; Path=/; HttpOnly"; // 设置 Set-Cookie 响应头，Path=/ 表示整个站点都有效，HttpOnly 表示客户端 JS 无法访问
                }
                resp.authMsg = "登录成功"; // 登录成功提示
            }
            else
            {
                resp.authMsg = err; // 登录失败提示
            }
        }
        else
        {
            resp.authOk = false;             // 未知的提交地址，设置登录/注册失败
            resp.authMsg = "未知的提交地址"; // 未知的提交地址提示
        }
        return true; // 返回 true 表示已生成响应
    }
    // 处理断点续传的一个分片
    // 请求形如：POST /upload?hash=xxx&name=a.bin&total=1048576&start=0
    // 请求体是本片的纯二进制数据，长度由 Content-Length 给出
    // 返回 true 表示已生成响应；false 表示数据还没收全，需要继续等
    bool processResumableUpload(int fd, Request &req, Response &resp)
    {
        (void)fd; // 未使用参数，避免编译器警告

        if (req.contentLength <= 0) // Content-Length 不存在或非法，直接返回错误
        {
            resp.bodyFileName = "/upload_result"; // 响应结果文件名
            resp.authRequest = true;              // 复用标记：表示这是一次 POST 提交
            resp.authOk = false;                  // 上传失败
            resp.authMsg = "缺少 Content-Length"; // 上传失败提示
            return true;                          // 返回 true 表示已生成响应
        }

        // 请求体没收全就继续等，别把半片数据写进文件
        if ((long long)req.recvMsg.size() < req.contentLength)
        {
            return false; // 请求体还没收全，需要继续等数据
        }

        string q = queryPart(req.rquestResourse); // 取查询串部分（不含 '?'）
        string hash = queryValue(q, "hash");      // 取查询串里的 hash 参数
        string name = queryValue(q, "name");      // 取查询串里的 name 参数
        string total = queryValue(q, "total");    // 取查询串里的 total 参数
        string start = queryValue(q, "start");    // 取查询串里的 start 参数

        string body = req.recvMsg.substr(0, (size_t)req.contentLength);
        // 取请求体的前 contentLength 字节作为本片数据
        req.recvMsg.erase(0, (size_t)req.contentLength); // 清除已处理的请求体数据，避免重复处理

        bool finished = false; // 标记是否上传完成
        string err;            // 用于保存错误信息
        bool ok = UploadManager::instance().writeChunk(hash, name,
                                                       atoll(total.c_str()), atoll(start.c_str()),
                                                       body.data(), body.size(), finished, err);
        // 调用 UploadManager 写入分片数据，返回是否成功、是否完成、错误信息
        resp.bodyFileName = "/upload_result";                             // 响应结果文件名
        resp.authRequest = true;                                          // 复用标记：表示这是一次 POST 提交
        resp.authOk = ok;                                                 // 上传是否成功
        resp.authMsg = ok ? (finished ? "上传完成" : "分片已接收") : err; // 上传成功提示或错误信息
        return true;                                                      // 返回 true 表示已生成响应
    }
}
// 绑定全局定时器与默认空闲超时，由 WebServer 启动时注入
void bindTimerList(TimerList *timerList, int timeoutSec)
{
    g_timerList = timerList;                            // 绑定全局定时器链表指针
    g_idleTimeout = (timeoutSec > 0) ? timeoutSec : 60; // 绑定全局默认空闲超时（秒），若传入值 <= 0，则使用默认值 60 秒
}
// 注入 epoll 实例描述符，供定时器回调关闭连接时摘除监控
void bindEpollFd(int epollFd)
{
    g_epollFd = epollFd; // 绑定全局 epoll 实例描述符，供定时器回调关闭连接时摘除监控
}
// 刷新指定连接的空闲超时；定时器未注入时安全地什么都不做
void touchConnTimer(int fd) // 刷新指定连接的空闲超时
{
    if (g_timerList != nullptr) // 定时器已注入，刷新指定连接的空闲超时
    {
        g_timerList->adjust(fd, g_idleTimeout); // 调整指定连接的定时器，延长空闲超时
    }
}

// 统一关闭连接：状态表、定时器、epoll、套接字一次清干净
void EventBase::closeConnection(int epollFd, int fd)
{
    if (fd < 0) // 文件描述符非法，直接返回
    {
        return;
    }

    // 先摘定时器，避免 tick 之后又拿到这个已经关闭的 fd
    if (g_timerList != nullptr)
    {
        g_timerList->remove(fd); // 移除指定连接的定时器，避免 tick 之后又拿到这个已经关闭的 fd
    }

    // 两张表各自带锁，erase 内部串行化
    requestStatus.erase(fd);  // 移除指定连接的请求状态对象
    responseStatus.erase(fd); // 移除指定连接的响应状态对象

    deleteWaitFd(epollFd, fd);          // 可能已不在 epoll 里，失败无妨
    connClose(fd);                      // 内部会处理 TLS 会话销毁
    LOGI << "连接 " << fd << " 已关闭"; // 记录日志
}
// 关闭所有仍在登记的连接：两个表里可能有同一个 fd，先去重
void EventBase::closeAll(int epollFd)
{
    vector<int> fds; // 用于保存所有仍在登记的连接的文件描述符
    {
        // fdList() 内部先把键拍成快照再返回，遍历期间不持锁
        set<int> uniq;                                // 去重集合
        vector<int> reqFds = requestStatus.fdList();  // 获取请求状态表中所有仍在登记的连接的文件描述符
        vector<int> rspFds = responseStatus.fdList(); // 获取响应状态表中所有仍在登记的连接的文件描述符
        uniq.insert(reqFds.begin(), reqFds.end());    // 将请求状态表中的文件描述符插入去重集合
        uniq.insert(rspFds.begin(), rspFds.end());    // 将响应状态表中的文件描述符插入去重集合
        fds.assign(uniq.begin(), uniq.end());         // 将去重后的文件描述符集合赋值给 fds
    }

    for (size_t i = 0; i < fds.size(); ++i) // 遍历所有仍在登记的连接的文件描述符
    {
        closeConnection(epollFd, fds[i]); // 关闭指定连接
    }
}

// 信号事件处理：从统一事件源管道读出信号值
void HandleSig::process()
{
    char signo = 0;                            // 用于保存读出的信号值
    ssize_t n = read(m_pipeReadFd, &signo, 1); // 从管道读出信号值
    if (n <= 0)                                // 读出失败或管道已关闭，直接返回
    {
        return; // 读出失败或管道已关闭，直接返回
    }

    if (signo == SIGALRM) // 如果读出的信号值是 SIGALRM，表示定时器到期
    {
        // 定时器到期检查：关闭所有空闲超时的连接
        if (m_timerList != nullptr)
        {
            m_timerList->tick(); // 调用定时器链表的 tick 方法，检查并关闭所有空闲超时的连接
        }

        // 每 60 次心跳清一次超时未完成的上传（1 小时没动就删掉三件套），
        // 否则中断的 .part 会一直占着磁盘
        static int cleanupTick = 0; // 静态变量，记录心跳次数
        if (++cleanupTick >= 60)    // 每 60 次心跳清一次超时未完成的上传
        {
            cleanupTick = 0;                              // 重置心跳次数
            UploadManager::instance().cleanupStale(3600); // 调用 UploadManager 清理超时未完成的上传，超时时间为 3600 秒（1 小时）
        }

        // 重新设置闹钟，保持每秒一次心跳
        alarm(1);
    }
}

// 处理新连接事件
/*
1：接受客户端连接
2：设置连接为非阻塞模式
3：将新连接添加到epoll监听
*/

void AcceptConn::process()
{
    // 初始化客户端地址结构长度
    clientAddrLen = sizeof(clientAddr);

    // 监听套接字工作在边缘触发模式，一次事件可能对应多个待建连接，
    // 必须循环 accept 到 EAGAIN；只 accept 一次会把队列里剩下的连接漏掉
    while (1)
    {
        clientAddrLen = sizeof(clientAddr);                                      // 重置客户端地址结构长度，避免 accept 时被修改
        int accFd = accept(m_listenFd, (sockaddr *)&clientAddr, &clientAddrLen); // 接受客户端连接
        if (accFd == -1)                                                         // 如果 accept 失败，检查错误码
        {
            if (errno == EINTR) // 如果被信号中断，继续循环接受连接
            {
                continue; // 继续循环接受连接
            }
            // EAGAIN 表示队列已空，本轮处理结束；其他错误记录后退出
            if (errno != EAGAIN && errno != EWOULDBLOCK) // 如果不是 EAGAIN 或 EWOULDBLOCK，记录错误日志
            {
                LOGW << "接受新连接失败，errno = " << errno; // 记录错误日志
            }
            break; // 本轮处理结束，退出循环
        }

        // 设置新连接为非阻塞模式
        setNonBlocking(accFd);

        // 将新连接添加到epoll监听
        if (addWaitFd(m_epollFd, accFd, true, true) != 0)
        {
            connClose(accFd); // 添加失败，关闭新连接
            continue;         // 继续循环接受下一个连接
        }

        // 登记空闲超时；到期未活动就由定时器关闭（回调里用全局 epoll 句柄，
        // 不能捕获 this —— 本对象在处理完后会被线程池销毁）
        if (g_timerList != nullptr) //  如果定时器已注入，登记空闲超时
        {
            g_timerList->add(accFd, g_idleTimeout, [](int fd)
                             {
                                 // 到期回调：关闭空闲连接
                                 LOGW << "连接 " << fd << " 空闲超时，关闭"; // 记录日志
                                 EventBase::closeConnection(g_epollFd, fd);
                                 // 调用 EventBase 的 closeConnection 方法关闭空闲连接
                             });
        }

        LOGI << "接受新连接 " << accFd << " 成功"; // 记录日志，表示接受新连接成功
    }
}
// 处理接收数据事件
/*
1：接收客户端数据
2：解析HTTP请求
3：根据请求类型构建响应
*/
void HandleRecv::process()
{
    // 记录开始处理事件的日志
    LOGI << "开始处理客户端 " << m_clientFd << " 的一个 HandleRecv 事件";
    // 初始化请求状态
    // 如果该文件描述符没有对应的Request对象，会自动创建一个新的
    requestStatus[m_clientFd];
    // 读取输入，检测是否是断开连接，否则处理请求
    char buf[2048];  // 数据接收缓冲区
    int recvLen = 0; // 实际接收到的数据长度
    while (1)
    {
        // 循环接收数据，直到缓冲区读取不到数据，或者请求消息处理完成时退出循环
        // 从客户端接收数据
        // 统一走 connRead：普通连接等价于 recv，TLS 连接自动走 SSL_read
        // 并把握手/读写中需要等待的情况统一映射成 EAGAIN
        recvLen = recv(m_clientFd, buf, 2048, 0); // 读取客户端数据到缓冲区 buf，最多读取 2048 字节
        // 处理接收结果
        // 对方关闭连接，直接断开连接，设置当前状态为HANDLE_ERROR，再退出循环
        if (recvLen == 0) // 如果接收长度为 0，表示客户端关闭连接
        {
            LOGI << "客户端 " << m_clientFd << " 关闭连接";  // 记录日志，表示客户端关闭连接
            requestStatus[m_clientFd].status = HANDLE_ERROR; // 设置当前状态为 HANDLE_ERROR，表示处理出错
            break;                                           // 退出循环，结束处理
        }
        // 如果缓冲区数据已经读完，退出读数据的状态
        if (recvLen == -1) // 如果接收长度为 -1，表示读取数据出错
        {
            // 接收错误处理
            if (errno != EAGAIN) // 如果错误码不是 EAGAIN，表示发生了其他错误
            {
                requestStatus[m_clientFd].status = HANDLE_ERROR;       // 设置当前状态为 HANDLE_ERROR，表示处理出错
                LOGE << "接收数据时返回 -1 (errno = " << errno << ")"; // 记录错误日志，表示接收数据时返回 -1，打印错误码
                break;                                                 // 退出循环，结束处理
            }
            // 假设缓冲区为空，表示需要等等数据发送，由于是EPOLLONESHOT，再退出循环，等再发来数据时再处理
            modifyWaitFd(m_epollFd, m_clientFd, true, true, false); // 修改 epoll 监听事件，重新注册读事件，等待下一次数据到来
            break;
        }
        // 成功接收到数据
        requestStatus[m_clientFd].recvMsg.append(buf, recvLen);
        // 有数据往来就续期一次，空闲超时只针对真正不活跃的连接
        touchConnTimer(m_clientFd);
        // 边接收数据边处理
        // 用于保存字符串查找结果的变量
        // 保存字符串查找结果，每次查找都可以用该变量暂时存储查询结果
        std::string::size_type endIndex = 0;
        // 状态1：处理HTTP请求行
        if (requestStatus[m_clientFd].status == HANDLE_INIT)
        {
            // 查找请求行结束标记 \r\n
            endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n");

            if (endIndex != string::npos) // 如果找到了请求行结束标记 \r\n
            {
                // 保存请求行
                // 解析请求行并更新状态
                requestStatus[m_clientFd].setRequstLine(requestStatus[m_clientFd].recvMsg.substr(0, endIndex + 2));
                // 删除已处理的请求行数据
                requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2); // 删除收到的数据中的请求行
                // 更新状态为处理请求头
                requestStatus[m_clientFd].status = HANDLE_HEAD; // 将状态设置为处理消息首部
                LOGI << "处理客户端" << m_clientFd << " 的请求行完成";
            }
        }
        // 状态2：处理HTTP请求头
        if (requestStatus[m_clientFd].status == HANDLE_HEAD)
        {
            string curLine; // 用于暂时存放获取的一行数据
            while (1)
            {
                // 查找头部行结束标记
                endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n"); // 查找请求头结束标记 \r\n
                if (endIndex == string::npos)                              // 如果没有找到请求头结束标记 \r\n，说明请求头还没收全，退出循环等待更多数据
                {
                    break;
                }
                // 提取并删除当前行
                curLine = requestStatus[m_clientFd].recvMsg.substr(0, endIndex + 2); // 提取当前行数据，包括 \r\n
                requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2);
                if (curLine == "\r\n")
                {
                    // 空行表示头部结束
                    // 如果是空行，将状态修改为等待解析消息体
                    requestStatus[m_clientFd].status = HANDLE_BODY;
                    // 如果是multipart/form-data类型，初始化文件处理状态
                    if (requestStatus[m_clientFd].msgHeader["Content-Type"] == "multipart/form-data") // 如果是multipart/form-data类型
                    {
                        requestStatus[m_clientFd].fileMsgStatus = FILE_BEGIN_FLAG; // 初始化文件处理状态为 FILE_BEGIN_FLAG，表示等待文件开始标志
                    }
                    LOGI << "处理客户端" << m_clientFd << " 的消息首部完成"; // 记录日志，表示处理客户端的消息首部完成
                    if (requestStatus[m_clientFd].requestMethod == "POST")   // 如果请求方法是 POST
                    {
                        LOGI << "客户端 " << m_clientFd << " 发送 POST 请求，开始处理请求体";
                    }
                    break; // 退出首部字段循环
                }
                // 解析并保存头部字段
                requestStatus[m_clientFd].addHeaderOpt(curLine);
            }
        }
        // 状态3：处理HTTP请求体
        // 如果是处理消息体的状态，根据请求类型执行特定的操作
        if (requestStatus[m_clientFd].status == HANDLE_BODY)
        {

            // GET请求处理
            if (requestStatus[m_clientFd].requestMethod == "GET")
            {
                responseStatus[m_clientFd].bodyFileName = stripQuery(requestStatus[m_clientFd].rquestResourse); // 去掉查询串，得到请求路径
                responseStatus[m_clientFd].sessionToken =
                    cookieValue(requestStatus[m_clientFd].msgHeader["Cookie"], "sessionid"); // 记录 Cookie 里的会话标识
                // 记录 Range 头，HandleSend 据此决定整份发送还是 206 区间发送
                responseStatus[m_clientFd].rangeHeader = requestStatus[m_clientFd].msgHeader["Range"]; // 记录 Range 头，HandleSend 据此决定整份发送还是 206 区间发送
                // 保留原始查询串，/upload/status 要从里面取 hash
                responseStatus[m_clientFd].rawQuery = queryPart(requestStatus[m_clientFd].rquestResourse); // 保留原始查询串，/upload/status 要从里面取 hash

                // 添加写事件监听
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 添加写事件监听，准备发送响应数据
                requestStatus[m_clientFd].status = HADNLE_COMPLATE;  // 将请求状态设置为处理完成
                LOGI << "客户端 " << m_clientFd << " 发送 GET 请求，已将请求资源构成 Response 写事件等待发送数据";
                break;
            }

            // POST请求处理（文件上传）
            if (requestStatus[m_clientFd].requestMethod == "POST")
            {
                std::string::size_type beginSize = requestStatus[m_clientFd].recvMsg.size(); // 记录当前请求体的大小，用于后续计算已接收的字节数

                // 文件上传处理逻辑
                if (requestStatus[m_clientFd].msgHeader["Content-Type"] == "multipart/form-data") // 如果 Content-Type 是 multipart/form-data，表示发送的是文件
                { // 如果发送的是文件

                    if (firstSegment(stripQuery(requestStatus[m_clientFd].rquestResourse)) == "upload") // 如果请求路径的第一段是 "upload"，表示这是一个文件上传请求
                    {
                        if (processResumableUpload(m_clientFd, requestStatus[m_clientFd], responseStatus[m_clientFd])) // 如果处理分片上传成功，返回 true 表示已生成响应
                        {
                            modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 添加写事件监听，准备发送响应数据
                            requestStatus[m_clientFd].status = HADNLE_COMPLATE; // 将请求状态设置为处理完成
                        }
                        else
                        {
                            // 分片还没收全，保持读监听等下一批数据
                            modifyWaitFd(m_epollFd, m_clientFd, true, true, false);
                        }
                        break;
                    }
                    // 表单提交（登录 / 注册）：单列一个分支，别让它落进文件上传逻辑
                    if (requestStatus[m_clientFd].msgHeader["Content-Type"] == "application/x-www-form-urlencoded") // 如果 Content-Type 是 application/x-www-form-urlencoded，表示发送的是表单数据
                    {
                        if (handleFormSubmit(m_clientFd, requestStatus[m_clientFd], responseStatus[m_clientFd])) // 如果处理表单提交成功，返回 true 表示已生成响应
                        {
                            // 认证结果已经算好，交给 HandleSend 统一回包
                            modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 添加写事件监听，准备发送响应数据
                            requestStatus[m_clientFd].status = HADNLE_COMPLATE; // 将请求状态设置为处理完成
                            LOGI << "客户端 " << m_clientFd << " 的表单提交处理完成，等待回包";
                        }
                        else
                        {
                            // 请求体没收全，保持读事件监听等下一批数据
                            modifyWaitFd(m_epollFd, m_clientFd, true, true, false);
                        }
                        break;
                    }

                    // 文件上传状态1：处理开始边界
                    if (requestStatus[m_clientFd].fileMsgStatus == FILE_BEGIN_FLAG)
                    {
                        LOGI << "客户端 " << m_clientFd << " 的 POST 请求用于上传文件，寻找文件头开始边界...";

                        // 查找边界行，查找\r\n
                        endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n");

                        // 当前状态下，\r\n 前的数据必须是文件信息开始的标志
                        if (endIndex != std::string::npos)
                        {
                            std::string flagStr = requestStatus[m_clientFd].recvMsg.substr(0, endIndex);

                            // 验证边界是否正确
                            if (flagStr == "--" + requestStatus[m_clientFd].msgHeader["boundary"])
                            { // 如果等于 "--" 加边界，进入下一个状态
                                // 进入文件头处理状态
                                requestStatus[m_clientFd].fileMsgStatus = FILE_HEAD; // 进入下一个状态
                                // 新一次上传，清空上次残留的文件名（该字段用 += 累积）
                                requestStatus[m_clientFd].recvFileName.clear();
                                // 删除已处理的边界行
                                requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2); // 将开始标志行删除（包括 /r/n）
                                LOGI << "客户端 " << m_clientFd << " 的 POST 请求体中找到文件头开始边界，正在处理文件头...";
                            }
                            else
                            {
                                // 边界错误，返回重定向响应
                                // 如果和边界不同，表示出错，直接返回重定向报文，重新请求文件列表
                                responseStatus[m_clientFd].bodyFileName = "/redirect";
                                modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 重置可读事件和可写事件，用于发送重定向回复报文
                                requestStatus[m_clientFd].status = HADNLE_COMPLATE;
                                LOGI << "客户端 " << m_clientFd << " 的 POST 请求体中没有找到文件头开始边界，添加重定向 Response 写事件，使客户端重定向到文件列表";
                                break;
                            }
                        }
                    }
                    // 文件传状态2：处理文件头
                    if (requestStatus[m_clientFd].fileMsgStatus == FILE_HEAD)
                    {
                        string strLine;
                        while (1)
                        {
                            // 查找 \r\n 表示一行数据
                            endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n");
                            if (endIndex != string::npos)
                            {
                                // 提取当前行
                                strLine = requestStatus[m_clientFd].recvMsg.substr(0, endIndex + 2);
                                requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2);
                                // 空行表示文件头结束
                                // 检测是否为空行，如果是空行，修改状态，退出
                                if (strLine == "\r\n")
                                {
                                    requestStatus[m_clientFd].fileMsgStatus = FILE_CONTENT;
                                    // 同名文件应当覆盖而非追加：进入内容阶段时先截断建空文件，
                                    // 后面的分块写入继续用 app 模式（否则每块都会重新截断，只剩最后一块）
                                    if (!requestStatus[m_clientFd].recvFileName.empty())
                                    {
                                        ofstream truncFile("filedir/" + requestStatus[m_clientFd].recvFileName,
                                                           ios::out | ios::trunc | ios::binary);
                                    }
                                    LOGI << "客户端" << m_clientFd << " 的 POST 请求体中文件头处理成功，正在接收并保存文件内容...";
                                    break;
                                }
                                // 查找filename字段
                                // 注意必须用赋值：写成 == 会让 endIndex 沿用上一行 "\r\n" 的位置，
                                // 使每一行都误判为包含 filename，erase 成空串后下面 operator[] 越界直接 abort
                                endIndex = strLine.find("filename");
                                if (endIndex != string::npos)
                                {
                                    // 提取文件名
                                    strLine.erase(0, endIndex + std::string("filename=\"").size()); // 将真正 filename 前的所有字符删除
                                    // 边界保护：strLine 可能已被截断为空串，strLine[i] 越界会触发断言
                                    for (size_t i = 0; i < strLine.size() && strLine[i] != '\"'; ++i)
                                    {
                                        // 保存文件名
                                        requestStatus[m_clientFd].recvFileName += strLine[i];
                                    }
                                    LOGI << "客户端 " << m_clientFd << " 的 POST 请求体中找到文件名字 " << requestStatus[m_clientFd].recvFileName << " ，继续处理文件头..." << endl;
                                }
                            }
                            else
                            {
                                // 证明没有找到完整行，退出循环等等更多数据
                                break;
                            }
                        }
                    }
                    // 文件上传状态3：处理文件内容
                    if (requestStatus[m_clientFd].fileMsgStatus == FILE_CONTENT)
                    {
                        // 以二进制模式打开文件
                        ofstream ofs("filedir/" + requestStatus[m_clientFd].recvFileName, ios::out | ios::app | ios::binary);
                        if (!ofs)
                        {
                            LOGE << "客户端 " << m_clientFd << " 的 POST 请求体所需要保存的文件打开失败，正在重新打开文件...";
                            break;
                        }
                        while (1)
                        {
                            // 计算剩余数据长度
                            int saveLen = requestStatus[m_clientFd].recvMsg.size();
                            if (saveLen == 0)
                            {
                                // 长度为空时退出循环，等等接收数据时再处理
                                break;
                            }
                            // 在剩余的字符当中搜索标志 \r
                            endIndex = requestStatus[m_clientFd].recvMsg.find('\r');
                            if (endIndex != std::string::npos)
                            { // 如果有 \r 后面有可能是文件结束标识
                                int boundarySecLen = requestStatus[m_clientFd].msgHeader["boundary"].size() + 8;
                                if (requestStatus[m_clientFd].recvMsg.size() - endIndex >= boundarySecLen)
                                {
                                    // 检查是否是结束边界
                                    // 判断后面这部分数据是否为结束边界"\r\n"
                                    if (requestStatus[m_clientFd].recvMsg.substr(endIndex, boundarySecLen) ==
                                        "\r\n--" + requestStatus[m_clientFd].msgHeader["boundary"] + "--\r\n")
                                    {
                                        if (endIndex == 0)
                                        { // 表示边界前的数据都已经写入文件，设置文件接收完成，进入下一个状态
                                            LOGI << "客户端 " << m_clientFd << " 的 POST 请求体中的文件数据接收并保存完成" << std::endl;
                                            // 文件接收完成
                                            requestStatus[m_clientFd].fileMsgStatus = FILE_COMPLATE;
                                            break;
                                        }

                                        // 如果后面不是结束标识，先将 \r 之前的所有数据写入文件，在循环的下一轮会进到上一个if，结束整个处理
                                        saveLen = endIndex;
                                    }
                                    else
                                    {
                                        // 如果不是边界，在 \r 后再次搜索 \r，如果搜索到了，写入的数据截至到第二个 \r，否则将所有数据写入
                                        // 写入边界前的数据
                                        endIndex = requestStatus[m_clientFd].recvMsg.find('\r', endIndex + 1);
                                        if (endIndex != std::string::npos)
                                        {
                                            saveLen = endIndex;
                                        }
                                    }
                                }
                                else
                                {
                                    if (endIndex == 0)
                                    {
                                        break;
                                    }
                                    // 否则将endinex前的数据写入文件
                                    saveLen = endIndex;
                                }
                            }
                            ofs.write(requestStatus[m_clientFd].recvMsg.c_str(), saveLen);
                            requestStatus[m_clientFd].recvMsg.erase(0, saveLen);
                        }
                        ofs.close();
                    }
                    //
                    if (requestStatus[m_clientFd].fileMsgStatus == FILE_COMPLATE)
                    {
                        // 设置响应消息的资源路径，在 HandleSend 中根据请求资源构建整个响应消息并发送
                        responseStatus[m_clientFd].bodyFileName = "/redirect";
                        // 完成后重置可读事件和可写事件，用于发送重定向回复报文
                        modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                        requestStatus[m_clientFd].status = HADNLE_COMPLATE;
                        LOGI << "客户端 " << m_clientFd << " 的 POST 请求体处理完成，添加 Response 写事件，发送重定向报文刷新文件列表" << endl;
                        break;
                    }
                }
                else
                {
                    // 非文件POST请求
                    responseStatus[m_clientFd].bodyFileName = "/redirect";
                    modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                    LOGI << "客户端 " << m_clientFd << " 的 POST 请求中接收到不能处理的数据，添加 Response 写事件，返回重定向到文件列表的报文" << endl;
                    break;
                }
            }
        }
    }
    // 请求处理完成后的清理工作
    if (requestStatus[m_clientFd].status == HADNLE_COMPLATE)
    {
        // 如果请求处理完成，将该套接字对应的请求删除
        LOGI << outHead("info") << "客户端 " << m_clientFd << " 的请求消息处理成功" << endl;
        // 成功完成，删除请求状态
        requestStatus.erase(m_clientFd);
    }
    else if (requestStatus[m_clientFd].status == HANDLE_ERROR)
    {
        // 错误处理: 关闭连接并清理资源
        // 请求处理错误，关闭该文件描述符，将该套接字对应的请求删除，从监听列表中删除该文件描述符
        LOGE << outHead("error") << "客户端 " << m_clientFd << " 的请求消息处理失败，关闭连接" << endl;
        // 先删除监听的文件描述符
        deleteWaitFd(m_epollFd, m_clientFd);
        // 再关闭文件描述符
        shutdown(m_clientFd, SHUT_WR);
        close(m_clientFd);
        requestStatus.erase(m_clientFd);
    }
};
// 处理发送数据事件
// 1.构建HTTP响应 2.发送响应数据 3.处理发送失败情况
void HandleSend::process()
{
    // 保护全局 responseStatus：多线程并发访问会导致哈希表损坏
    std::lock_guard<std::mutex> statusLock(g_statusMutex);
    LOGI << "开始处理客户端 " << m_clientFd << " 的一个 HandleSend 事件" << endl;
    // 检查是否有等待处理的响应
    if (responseStatus.find(m_clientFd) == responseStatus.end())
    {
        LOGI << outHead("info") << "客户端 " << m_clientFd << " 没有要处理的响应消息" << endl;
        return;
    }
    // 状态1：初始化响应
    if (responseStatus[m_clientFd].status == HANDLE_INIT)
    {
        // 防御：连接关闭后 fd 可能被内核立即复用，新连接在 accept 时重置了状态，
        // 而旧的发送任务仍在执行，此时 bodyFileName 为空，下面的 substr(1, ...) 会抛 out_of_range
        if (responseStatus[m_clientFd].bodyFileName.empty())
        {
            return;
        }
        // 解析请求类型和文件名
        string opera, filename;
        if (responseStatus[m_clientFd].bodyFileName == "/")
        {
            // 根目录请求
            opera = "/";
        }
        else
        {
            // 如果不是访问根目录，根据/对URL中路径 进行分隔，找到要执行的操作和操作文件
            int i = 1;
            while (i < responseStatus[m_clientFd].bodyFileName.size() && responseStatus[m_clientFd].bodyFileName[i] != '/')
            {
                ++i;
            }
            // 检查是否包含操作和对应的文件名，如果不满足 操作+文件名的格式，设置为重定向操作，将页面重定向到文件列表页面
            if (i < responseStatus[m_clientFd].bodyFileName.size() - 1)
            {
                opera = responseStatus[m_clientFd].bodyFileName.substr(1, i - 1);
                filename = responseStatus[m_clientFd].bodyFileName.substr(i + 1);
            }
            else
            {
                opera = "redirect";
            }
        }
        // 根据请求类型构造响应
        // 文件列表请求
        if (opera == "/")
        {
            // 如果是根目录，返回文件夹中所有文件名字
            // 添加状态行（构建状态行）
            responseStatus[m_clientFd].beforeBodyMsg = getStatusLine("HTTP/1.1", "200", "OK");
            // 生成文件列表HTML
            getFileLIstPage(responseStatus[m_clientFd].msgBody);
            // 构建消息头
            responseStatus[m_clientFd].msgBodyLen = responseStatus[m_clientFd].msgBody.size();
            // 根据消息体的数据长度添加头部信息
            responseStatus[m_clientFd].beforeBodyMsg += getMessHeader(to_string(responseStatus[m_clientFd].msgBodyLen), "html");
            // 加入一个空行
            responseStatus[m_clientFd].beforeBodyMsg += "\r\n";
            // 发送阶段用的是 beforeBodyMsgLen（状态行+首部的字节数），必须在这里赋值；
            // msgBodyLen 要保留为 HTML 正文长度，不能覆盖成首部长度
            responseStatus[m_clientFd].beforeBodyMsgLen = responseStatus[m_clientFd].beforeBodyMsg.size();
            // 设置标识、转换到发送数据的状态
            responseStatus[m_clientFd].bodyType = HTML_TYPE;
            responseStatus[m_clientFd].status = HANDLE_HEAD;
            responseStatus[m_clientFd].curStatusHasSenLen = 0;
            LOGI << "客户端 " << m_clientFd << " 的响应消息用来返回文件列表页面，状态行和消息体已构建完成" << endl;
        }
        else if (opera == "download")
        {
            // 文件下载请求
            // 先校验文件名，防止 ../ 路径穿越读取项目外的任意文件
            if (!isSafeFileName(filename))
            {
                LOGI << outHead("error") << "客户端 " << m_clientFd << " 的下载请求包含非法文件名，重定向到文件列表" << endl;
                responseStatus[m_clientFd] = Response(); // 重置Response
                responseStatus[m_clientFd].bodyFileName = "/redirect";
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                return;
            }
            // 构建状态行
            responseStatus[m_clientFd].beforeBodyMsg = getStatusLine("HTTP/1.1", "200", "OK");
            responseStatus[m_clientFd].fileMsgFd = open(("filedir/" + filename).c_str(), O_RDONLY);
            if (responseStatus[m_clientFd].fileMsgFd == -1)
            {
                // 文件打开失败，返回重定向
                LOGI << outHead("error") << "客户端 " << m_clientFd << " 的请求消息要下载文件 " << filename << " ，但是文件打开失败，退出当前函数，重新进入用于返回重定向报文，重定向到文件列表" << endl;
                responseStatus[m_clientFd] = Response(); // 重置Response
                responseStatus[m_clientFd].bodyFileName = "/redirect";
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 重置写事件
            }
            else
            {
                // 获取文件信息
                struct stat fileStat;
                fstat(responseStatus[m_clientFd].fileMsgFd, &fileStat);
                // 获取文件长度，作为消息体长度
                responseStatus[m_clientFd].msgBodyLen = fileStat.st_size;
                // 根据消息体构建消息首部（第3参是重定向地址，第4参才是 Content-Range，别传错位置）
                responseStatus[m_clientFd].beforeBodyMsg += getMessHeader(std::to_string(responseStatus[m_clientFd].msgBodyLen), "file", "", to_string(responseStatus[m_clientFd].msgBodyLen - 1));
                // 加入一个空行
                responseStatus[m_clientFd].beforeBodyMsg += "\r\n";
                responseStatus[m_clientFd].beforeBodyMsgLen = responseStatus[m_clientFd].beforeBodyMsg.size();
                // 设置标识，转换到发送数据的状态
                responseStatus[m_clientFd].bodyType = FILE_TYPE;   // 设置消息体的类型
                responseStatus[m_clientFd].status = HANDLE_HEAD;   // 设置状态为处理消息头
                responseStatus[m_clientFd].curStatusHasSenLen = 0; // 设置当前已发送的数据长度为0
                LOGI << "客户端 " << m_clientFd << " 的请求消息要下载文件 " << filename << " ，文件打开成功，根据文件构建响应消息状态行和头部信息成功" << endl;
            }
        }
        else if (opera == "delete")
        {
            // 先校验文件名，防止 ../ 路径穿越删除项目外的任意文件
            if (!isSafeFileName(filename))
            {
                cout << outHead("error") << "客户端 " << m_clientFd << " 的删除请求包含非法文件名，已拒绝" << endl;
                responseStatus[m_clientFd] = Response();               // 重置Response
                responseStatus[m_clientFd].bodyFileName = "/redirect"; // 重定向回文件列表
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                return;
            }
            // 在本地删除文件
            int ret = remove(("filedir/" + filename).c_str());
            if (ret != 0)
            {
                cout << outHead("error") << "客户端 " << m_clientFd << " 的请求消息要删除文件 " << filename << " 但是文件删除失败" << endl;
            }
            else
            {
                cout << outHead("info") << "客户端 " << m_clientFd << " 的请求消息要删除文件 " << filename << " 且文件删除成功" << endl;
            }
            // 不管文件删除是否成功，都要重定向到文件列表页面
            responseStatus[m_clientFd] = Response();               // 重置Response
            responseStatus[m_clientFd].bodyFileName = "/redirect"; // 设置为重定向报文
            cout << outHead("info") << "客户端 " << m_clientFd << " 的请求消息处理完成，发送重定向报文" << endl;
            // 重置EPOLLONESHOT，之后直接退出函数，使得可以再次进入函数重新构建文件列表的响应消息
            modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
            return;
        }
        else
        {
            // 其他请求(重定向)
            // 添加状态行
            responseStatus[m_clientFd].beforeBodyMsg = getStatusLine("HTTP/1.1", "302", "Moved Temporarily");
            // 构建重定向的消息首部
            responseStatus[m_clientFd].beforeBodyMsg += getMessHeader("0", "html", "/", "");
            // 加入一个空行
            responseStatus[m_clientFd].beforeBodyMsg += "\r\n";
            responseStatus[m_clientFd].beforeBodyMsgLen = responseStatus[m_clientFd].beforeBodyMsg.size();
            // 重定向报文没有消息体，走 EMPTY_TYPE 分支即可完成发送
            responseStatus[m_clientFd].bodyType = EMPTY_TYPE;  // 设置消息体的类型
            responseStatus[m_clientFd].status = HANDLE_HEAD;   // 缺少这行会让 status 停在 HANDLE_INIT，while(1) 变成死循环
            responseStatus[m_clientFd].curStatusHasSenLen = 0; // 设置当前已发送的数据长度为0
            cout << outHead("info") << "客户端 " << m_clientFd << " 的响应报文是重定向报文，状态行和消息首部已构建完成" << endl;
        }
    }
    while (1)
    {
        long long sentLen = 0;
        // 注意：必须是比较，否则每次进入都会把状态强制改回 HANDLE_HEAD，头部会被重复发送
        if (responseStatus[m_clientFd].status == HANDLE_HEAD)
        {
            // 开始发送消息体之前的所有数据
            sentLen = responseStatus[m_clientFd].curStatusHasSenLen;
            sentLen = send(m_clientFd, responseStatus[m_clientFd].beforeBodyMsg.c_str() + sentLen, responseStatus[m_clientFd].beforeBodyMsgLen - sentLen, 0);
            // 处理发送结果
            if (sentLen == -1)
            {
                if (errno != EAGAIN)
                {
                    // 非EAGAIN错误表示发送失败
                    // 如果不是缓冲区满，设置发送失败状态，并退出循环
                    responseStatus[m_clientFd].status = HANDLE_ERROR;
                    cout << outHead("error") << "发送响应体和消息首部时返回 -1 (errno = " << errno << ")" << endl;
                    break;
                }
                // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发
                break; // EAGAIN错误等待下次继续发送
            }
            // 更新已发送数据长度
            responseStatus[m_clientFd].curStatusHasSenLen += sentLen;
            // 如果数据已经发送完成，将状态设置为发送消息体
            if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].beforeBodyMsgLen)
            {
                responseStatus[m_clientFd].status = HANDLE_BODY;   // 设置为正在处理消息体的状态
                responseStatus[m_clientFd].curStatusHasSenLen = 0; // 设置已经发送的数据长度为 0
                cout << outHead("info") << "客户端 " << m_clientFd << " 响应消息的状态行和消息首部发送完成，正在发送消息体..." << endl;

                // 如果发送的是文件，输出提示信息
                if (responseStatus[m_clientFd].bodyType == FILE_TYPE)
                {
                    cout << outHead("info") << "客户端 " << m_clientFd << " 请求的是文件，开始发送文件 " << responseStatus[m_clientFd].bodyFileName << " ..." << endl;
                }
            }
        }
        // 检查是否发送完成
        if (responseStatus[m_clientFd].status == HANDLE_BODY)
        {
            // 根据是否发送完成
            if (responseStatus[m_clientFd].bodyType == HTML_TYPE)
            {
                // 消息体为 HTML 页面时的发送方法
                sentLen = responseStatus[m_clientFd].curStatusHasSenLen;
                sentLen = send(m_clientFd, responseStatus[m_clientFd].msgBody.c_str() + sentLen, responseStatus[m_clientFd].msgBodyLen - sentLen, 0);
                if (sentLen == -1)
                {
                    if (errno != EAGAIN)
                    {
                        // 如果不是缓冲区满，设置发送失败状态，并退出循环
                        responseStatus[m_clientFd].status = HANDLE_ERROR;
                        cout << outHead("error") << "发送 HTML 消息体时返回 -1 (errno = " << errno << ")" << endl;
                        break;
                    }
                    // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发送
                    break;
                }
                responseStatus[m_clientFd].curStatusHasSenLen += sentLen;

                // 如果数据已经发送完成，将状态设置为发送消息体
                if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].msgBodyLen)
                {
                    responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为正在处理消息体的状态
                    responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0
                    std::cout << outHead("info") << "客户端 " << m_clientFd << " 请求的是 HTML 文件，文件发送成功" << std::endl;
                    break;
                }
            }
            else if (responseStatus[m_clientFd].bodyType == FILE_TYPE)
            {
                // 注意：sendfile 的返回值必须保留，不能先被 curStatusHasSenLen 覆盖，
                // 否则错误检测失效且已发送长度永远不推进（会无限重发）
                off_t sendOffset = static_cast<off_t>(responseStatus[m_clientFd].curStatusHasSenLen);
                ssize_t sendRet = sendfile(m_clientFd, responseStatus[m_clientFd].fileMsgFd, &sendOffset,
                                           responseStatus[m_clientFd].msgBodyLen - responseStatus[m_clientFd].curStatusHasSenLen);
                if (sendRet == -1)
                {
                    if (errno != EAGAIN)
                    {
                        // 如果不是缓冲区满，设置发送失败状态
                        responseStatus[m_clientFd].status = HANDLE_ERROR;
                        cout << outHead("error") << "发送文件时返回 -1 (errno = " << errno << ")" << endl;
                        break;
                    }
                    // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发送
                    break;
                }
                // 累加已经发送的数据长度
                responseStatus[m_clientFd].curStatusHasSenLen += static_cast<unsigned long>(sendRet);
                // 文件发送完成之后，重置 Response 为访问根目录的响应，向客户端传递文件列表
                if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].msgBodyLen)
                {
                    responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为事件处理完成
                    responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0

                    std::cout << outHead("info") << "客户端 " << m_clientFd << " 请求的文件发送完成" << std::endl;
                    break;
                }
            }
            else if (responseStatus[m_clientFd].bodyType == EMPTY_TYPE)
            {
                // 空响应体
                // 消息体为空时直接进入下个状态，目前用于重定向报文的消息体发送
                responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为事件处理完成
                responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0
                std::cout << outHead("info") << "客户端 " << m_clientFd << " 的重定向报文发送成功" << std::endl;
                break;
            }
        }
        // 错误处理
        if (responseStatus[m_clientFd].status == HANDLE_ERROR)
        {
            // 如果是出错状态，退出 while 处理
            break;
        }
        // 兜底：状态既不是 HEAD / BODY，也不是 ERROR（典型场景：连接关闭后 fd 被内核复用，
        // 新连接在 accept 时 erase 了状态，而旧的发送任务仍在跑，读到的是全新的 HANDLE_INIT 对象）。
        // 不在这里退出的话，while(1) 会三选一全不命中，纯空转把 CPU 打满。
        if (responseStatus[m_clientFd].status == HANDLE_INIT ||
            responseStatus[m_clientFd].status == HADNLE_COMPLATE)
        {
            break;
        }
    }
    // 发送完毕之后的清理工作
    if (responseStatus[m_clientFd].status == HADNLE_COMPLATE)
    {
        // 成功完成，删除响应状态
        responseStatus.erase(m_clientFd);
        modifyWaitFd(m_epollFd, m_clientFd, true, true, false); // 不再监听写事件
        cout << outHead("info") << "客户端 " << m_clientFd << " 的响应报文发送成功" << endl;
    }
    else if (responseStatus[m_clientFd].status == HANDLE_ERROR)
    {
        // 错误处理: 关闭连接并清理资源
        responseStatus.erase(m_clientFd);
        modifyWaitFd(m_epollFd, m_clientFd, true, true, false);
        // 关闭文件描述符
        shutdown(m_epollFd, SHUT_WR);
        close(m_clientFd);
        cout << outHead("error") << "客户端 " << m_clientFd << " 的响应报文发送失败，关闭相关的文件描述符" << endl;
    }
    else
    {
        // 如果不是完成了数据传输或出错，应该重置 EPOLLSHOT 事件，保证写事件可以继续产生，继续传输数据
        modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
        // 退出函数，当执行失败时或数据传输完成时才需要关闭文件
        return;
    }
    if (responseStatus[m_clientFd].bodyType == FILE_TYPE)
    {
        close(responseStatus[m_clientFd].fileMsgFd);
    }
}
/**
 *@brief 构建HTTP状态行
 *@return 状态行字符串
 */
string HandleSend::getStatusLine(const std::string &httpVersion, const std::string &statusCode, const std::string &statusDes)
{
    string statusLine;
    // 记录状态行相关的参数
    responseStatus[m_clientFd].responseHttpVersion = httpVersion;
    responseStatus[m_clientFd].responseStatusCode = statusCode;
    responseStatus[m_clientFd].responseStatusDes = statusDes;
    // 构建状态行
    statusLine = httpVersion + " ";
    statusLine += statusCode + " ";
    statusLine += statusDes + "\r\n";
    return statusLine;
}

/**
 *@brief 构建文件列表HTML页面
 *@param fileListHtml    输出参数，存储生成的HTML
 */
void HandleSend::getFileLIstPage(string &fileListHtml)
{
    // 获取文件列表
    vector<string> fileVec;
    getFileVec("filedir", fileVec);
    // 读取HTML模板文件（构建页面）
    ifstream fileListStream("html/filelist.html", ios::in);
    string tempLine;
    // 复制模板文件开始部分（首先读取文件列表的 <!--filelist_label--> 注释前的语句）
    while (1)
    {
        getline(fileListStream, tempLine);
        if (tempLine == "<!--filelist_label-->")
        {
            break;
        }
        fileListHtml += tempLine + "\n";
    }
    // 插入文件列表内容
    for (const auto &filename : fileVec)
    {
        fileListHtml += "            <tr><td class=\"col1\">" + filename +
                        "</td> <td class=\"col2\"><a href=\"download/" + filename +
                        "\">下载</a></td> <td class=\"col3\"><a href=\"delete/" + filename +
                        "\" onclick=\"return confirmDelete();\">删除</a></td></tr>" + "\n";
    }
    // 将文件列表注释后的语句加入后面
    while (getline(fileListStream, tempLine))
    {
        fileListHtml += tempLine + "\n";
    }
}
/**
 *@brief 获取目录中的文件列表
 *@param dirName 目录路径
 *@param resVec 输出参数，存储文件列表
 */
void HandleSend::getFileVec(const string dirName, vector<string> &resVec)
{
    // 打开目录
    DIR *dir;
    dir = opendir(dirName.c_str());
    struct dirent *stdinfo;
    // 遍历目录项
    while (1)
    {
        // 获取文件夹中的一个文件
        stdinfo = readdir(dir);
        if (stdinfo == nullptr)
        {
            break;
        }
        resVec.push_back(stdinfo->d_name);
        if (resVec.back() == "." || resVec.back() == "..")
        {
            resVec.pop_back();
        }
    }
}
/**
 * @brief 构建HTTP消息头
 * @param contentLength 消息体长度
 * @param contentType 消息体类型
 * @param redirectLoction 重写向位置（可选）
 * @param contentRange 内容范围（可选）
 * @param 格式化之后的消息头字符串
 */
string HandleSend::getMessHeader(const string contentLength, const string contentType, const string redirectLocation, const string contentRange)
{
    string headerOpt;
    // 添加消息体长度字段
    if (contentLength != "")
    {
        headerOpt += "Content-Length: " + contentLength + "\r\n";
    }
    if (contentType != "")
    {

        // 注意：这里判断的是 contentType，不是 contentLength（原来两个分支写反了）
        if (contentType == "html")
        {
            headerOpt += "Content-Type: text/html;charset=UTF-8\r\n"; // 发送网页时指定的类型
        }
        else if (contentType == "file")
        {
            headerOpt += "Content-Type: application/octet-stream\r\n"; // 发送文件时指定的类型
        }
    }
    // 添加重定向位置字段
    if (redirectLocation != "")
    {
        headerOpt += "Location: " + redirectLocation + "\r\n";
    }
    // 添加文件范围的字段
    if (contentRange != "")
    {
        headerOpt += "Content-Range: " + contentRange + "\r\n";
    }
    headerOpt += "Connection: keep-alive\r\n";
    return headerOpt;
}
// ==================================================================
// 定时器注入 + 统一关闭 + 信号处理
// ==================================================================