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

        // 分片上传接口要求登录：未登录时丢弃已收的请求体，仍按上传结果协议返回 ERR，
        // 这样连接可以继续复用，客户端也能拿到明确原因
        string sessUser;
        if (!validateSession(cookieValue(req.msgHeader["Cookie"], "sessionid"), sessUser))
        {
            req.recvMsg.erase(0, (size_t)req.contentLength);
            resp.bodyFileName = "/upload_result";
            resp.authRequest = true;
            resp.authOk = false;
            resp.authMsg = "未登录，请先登录后再上传";
            LOGW << "未登录尝试分片上传，已拒绝";
            return true;
        }

        string q = queryPart(req.rquestResourse); // 取查询串部分（不含 '?'）
        string hash = queryValue(q, "hash");      // 取查询串里的 hash 参数
        string name = queryValue(q, "name");      // 取查询串里的 name 参数
        string total = queryValue(q, "total");    // 取查询串里的 total 参数
        string start = queryValue(q, "start");    // 取查询串里的 start 参数
        string md5 = queryValue(q, "md5");        // 可选的全文件 MD5 校验参数

        string body = req.recvMsg.substr(0, (size_t)req.contentLength);
        // 取请求体的前 contentLength 字节作为本片数据
        req.recvMsg.erase(0, (size_t)req.contentLength); // 清除已处理的请求体数据，避免重复处理

        bool finished = false; // 标记是否上传完成
        string err;            // 用于保存错误信息
        bool ok = UploadManager::instance().writeChunk(hash, name,
                                                       atoll(total.c_str()), atoll(start.c_str()),
                                                       body.data(), body.size(), finished, err, md5);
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
    // 读端注册的是 EPOLLIN|EPOLLET|EPOLLONESHOT：这里必须一次把管道读干，
    // 再重新武装。旧写法每次只 read 1 字节 + 水平触发，主线程会反复取到
    // 同一个 fd 并派发空任务，一次 SIGALRM 能放大成上千个 HandleSig，
    // 把事件队列和日志打爆，真正的注册/登录请求只能排队（浏览器转圈）。
    bool sawAlarm = false;
    for (;;)
    {
        char signo = 0;
        ssize_t n = read(m_pipeReadFd, &signo, 1);
        if (n <= 0)
        {
            break; // EAGAIN：已读干；0 表示对端关闭
        }
        if (signo == SIGALRM)
        {
            sawAlarm = true;
        }
    }

    if (sawAlarm)
    {
        // 定时器到期检查：关闭所有空闲超时的连接
        if (m_timerList != nullptr)
        {
            m_timerList->tick();
        }

        // 每 60 次心跳清一次超时未完成的上传（1 小时没动就删三件套）
        static int cleanupTick = 0;
        if (++cleanupTick >= 60)
        {
            cleanupTick = 0;
            UploadManager::instance().cleanupStale(3600);
        }
    }

    // 重新武装管道读端，等下一次信号（不清零就会永久静默，定时器不再走）
    modifyWaitFd(m_epollFd, m_pipeReadFd, true, true, false);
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
    char buf[65536]; // 数据接收缓冲区（原 2048 太小：网页上传每个 recv 批次都会 open/write/close 一次文件，2MB 要 1024 次，放到 64KB 提速 30 倍）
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

            // 无需请求体的路由：除 GET 外，会改变服务端状态的 /delete 与 /upload/abort
            // 也接受 POST/DELETE（RFC 9110 中 GET 应为安全方法）；方法校验在 HandleSend 里做
            const string &reqMethod = requestStatus[m_clientFd].requestMethod;
            string reqPathOnly = stripQuery(requestStatus[m_clientFd].rquestResourse);
            bool stateChangingPath = (reqPathOnly.rfind("/delete/", 0) == 0) || (reqPathOnly == "/upload/abort");
            bool noBodyRoute = (reqMethod == "GET") ||
                               ((reqMethod == "POST" || reqMethod == "DELETE") && stateChangingPath &&
                                requestStatus[m_clientFd].contentLength == 0);
            if (noBodyRoute)
            {
                responseStatus[m_clientFd].bodyFileName = reqPathOnly; // 去掉查询串，得到请求路径
                responseStatus[m_clientFd].requestMethod = reqMethod;  // 记录方法，HandleSend 据此做方法校验
                responseStatus[m_clientFd].sessionToken =
                    cookieValue(requestStatus[m_clientFd].msgHeader["Cookie"], "sessionid"); // 记录 Cookie 里的会话标识
                // 记录 Range 头，HandleSend 据此决定整份发送还是 206 区间发送
                responseStatus[m_clientFd].rangeHeader = requestStatus[m_clientFd].msgHeader["Range"]; // 记录 Range 头，HandleSend 据此决定整份发送还是 206 区间发送
                // 保留原始查询串，/upload/status 要从里面取 hash
                responseStatus[m_clientFd].rawQuery = queryPart(requestStatus[m_clientFd].rquestResourse); // 保留原始查询串，/upload/status 要从里面取 hash

                // 添加写事件监听
                requestStatus[m_clientFd].status = HADNLE_COMPLATE;    // 将请求状态设置为处理完成
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 添加写事件监听，准备发送响应数据
                LOGI << "客户端 " << m_clientFd << " 发送 " << reqMethod << " 请求，已将请求资源构成 Response 写事件等待发送数据";
                requestStatus.erase(m_clientFd); // 立即清掉请求态：operator[] 不会重置旧 status，留下 COMPLETE 会吞掉同连接的下一个请求
                LOGI << "客户端 " << m_clientFd << " 的请求消息处理成功";
                return;
            }

            // POST请求处理（文件上传）
            if (requestStatus[m_clientFd].requestMethod == "POST")
            {
                string::size_type beginSize = requestStatus[m_clientFd].recvMsg.size(); // 记录当前请求体的大小，用于后续计算已接收的字节数

                // 文件上传处理逻辑
                // 表单提交（登录 / 注册）：必须是 multipart 分支的「兄弟」，
                // 早先把它嵌在 multipart 的 if 里，urlencoded 的 POST 连入口都进不去，
                // 既不回包也不关连接，浏览器只能一直干等
                if (requestStatus[m_clientFd].msgHeader["Content-Type"] == "application/x-www-form-urlencoded") // 如果 Content-Type 是 application/x-www-form-urlencoded，表示发送的是表单数据
                {
                    if (handleFormSubmit(m_clientFd, requestStatus[m_clientFd], responseStatus[m_clientFd])) // 如果处理表单提交成功，返回 true 表示已生成响应
                    {
                        // 认证结果已经算好，交给 HandleSend 统一回包
                        requestStatus[m_clientFd].status = HADNLE_COMPLATE;    // 将请求状态设置为处理完成
                        modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 添加写事件监听，准备发送响应数据
                        LOGI << "客户端 " << m_clientFd << " 的表单提交处理完成，等待回包";
                        requestStatus.erase(m_clientFd); // 立即清掉请求态：operator[] 不会重置旧 status，留下 COMPLETE 会吞掉同连接的下一个请求
                        LOGI << "客户端 " << m_clientFd << " 的请求消息处理成功";
                        return;
                    }
                    // 数据没收全：继续 recv 循环把本批数据读干；等 recv 返回 EAGAIN 时由统一分支重挂 EPOLLIN
                    continue;
                }
                // 断点续传客户端（ul_client / curl --data-binary）：Content-Type 不是 multipart/form-data；
                // 浏览器网页表单上传是 multipart/form-data 的 POST /upload，留给下面的 multipart 分支
                if (firstSegment(stripQuery(requestStatus[m_clientFd].rquestResourse)) == "upload" &&
                    requestStatus[m_clientFd].msgHeader["Content-Type"] != "multipart/form-data")
                {
                    if (processResumableUpload(m_clientFd, requestStatus[m_clientFd], responseStatus[m_clientFd])) // 如果处理分片上传成功，返回 true 表示已生成响应
                    {
                        requestStatus[m_clientFd].status = HADNLE_COMPLATE;    // 将请求状态设置为处理完成
                        modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 添加写事件监听，准备发送响应数据
                        requestStatus.erase(m_clientFd); // 立即清掉请求态：operator[] 不会重置旧 status，留下 COMPLETE 会吞掉同连接的下一个请求
                        LOGI << "客户端 " << m_clientFd << " 的请求消息处理成功";
                        return;
                    }
                    // 数据没收全：继续 recv 循环把本批数据读干；等 recv 返回 EAGAIN 时由统一分支重挂 EPOLLIN
                    continue;
                }

                // 网页表单上传必须已登录（首页本来就要登录，这里拦住直接伪造的 POST）
                if (requestStatus[m_clientFd].msgHeader["Content-Type"] == "multipart/form-data")
                {
                    string uploadUser;
                    if (!validateSession(cookieValue(requestStatus[m_clientFd].msgHeader["Cookie"], "sessionid"), uploadUser))
                    {
                        LOGW << "客户端 " << m_clientFd << " 未登录尝试网页上传，跳回登录页";
                        responseStatus[m_clientFd].bodyFileName = "/redirect";
                        requestStatus[m_clientFd].status = HADNLE_COMPLATE;
                        modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                        requestStatus.erase(m_clientFd);
                        return;
                    }
                }

                if (requestStatus[m_clientFd].msgHeader["Content-Type"] == "multipart/form-data") // 如果 Content-Type 是 multipart/form-data，表示发送的是文件
                {                                                                                 // 如果发送的是文件

                    // 文件上传状态1：处理开始边界
                    if (requestStatus[m_clientFd].msgHeader["Content-Type"] == "multipart/form-data")
                    { // 如果发送的是文件

                        // 文件上传状态1：处理开始边界
                        if (requestStatus[m_clientFd].fileMsgStatus == FILE_BEGIN_FLAG)
                        {
                            LOGI << "客户端 " << m_clientFd << " 的 POST 请求用于上传文件，寻找文件头开始边界...";

                            // 查找边界行，查找\r\n
                            endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n");

                            // 当前状态下，\r\n 前的数据必须是文件信息开始的标志
                            if (endIndex != string::npos)
                            {
                                string flagStr = requestStatus[m_clientFd].recvMsg.substr(0, endIndex); // 获取当前行数据（不包括 \r\n）

                                // 验证边界是否正确
                                if (flagStr == "--" + requestStatus[m_clientFd].msgHeader["boundary"])
                                { // 如果等于 "--" 加边界，进入下一个状态
                                    // 进入文件头处理状态
                                    requestStatus[m_clientFd].fileMsgStatus = FILE_HEAD; // 进入下一个状态
                                    // 删除已处理的边界行
                                    requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2); // 将开始标志行删除（包括 /r/n）
                                    LOGI << "客户端 " << m_clientFd << " 的 POST 请求体中找到文件头开始边界，正在处理文件头...";
                                }
                                else
                                {
                                    // 边界错误，返回重定向响应
                                    // 如果和边界不同，表示出错，直接返回重定向报文，重新请求文件列表
                                    responseStatus[m_clientFd].bodyFileName = "/redirect"; // 设置响应体为重定向页面
                                    requestStatus[m_clientFd].status = HADNLE_COMPLATE;    // 将请求状态设置为处理完成
                                    modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 重置可读事件和可写事件，用于发送重定向回复报文
                                    LOGE << "客户端 " << m_clientFd << " 的 POST 请求体中没有找到文件头开始边界，添加重定向 Response 写事件，使客户端重定向到文件列表";
                                    requestStatus.erase(m_clientFd); // 立即清掉请求态：operator[] 不会重置旧 status，留下 COMPLETE 会吞掉同连接的下一个请求
                                    LOGI << "客户端 " << m_clientFd << " 的请求消息处理成功";
                                    return;

                                }
                            }
                        }

                        // 文件传状态2：处理文件头
                        if (requestStatus[m_clientFd].fileMsgStatus == FILE_HEAD)
                        {
                            std::string strLine; // 用于暂时存放获取的一行数据
                            while (1)
                            {
                                // 查找 \r\n 表示一行数据
                                endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n");
                                if (endIndex != string::npos)
                                {
                                    // 提取当前行
                                    strLine = requestStatus[m_clientFd].recvMsg.substr(0, endIndex + 2); // 获取这一行的数据信息
                                    requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2);            // 删除这一行信息

                                    // 空行表示文件头结束
                                    // 检测是否为空行，如果是空行，修改状态，退出
                                    if (strLine == "\r\n")
                                    {
                                        // 网页上传的文件名只允许 filedir 下的单层文件名
                                        string upName = requestStatus[m_clientFd].recvFileName;
                                        if (!isSafeFileName(upName) || upName.find('/') != string::npos ||
                                            upName.find('\\') != string::npos || upName == "." || upName == "..")
                                        {
                                            LOGE << "客户端 " << m_clientFd << " 网页上传文件名非法：" << upName;
                                            responseStatus[m_clientFd].bodyFileName = "/redirect";
                                            requestStatus[m_clientFd].status = HADNLE_COMPLATE;
                                            modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                                            requestStatus.erase(m_clientFd);
                                            return;
                                        }
                                        // 同名旧文件先截断：之后每个 recv 批次都用 app 追加写入，不先清空会接到旧文件末尾
                                        { ofstream truncOfs(("filedir/" + upName).c_str(), ios::out | ios::trunc | ios::binary); }
                                        requestStatus[m_clientFd].fileMsgStatus = FILE_CONTENT; // 修改状态为处理文件内容
                                        LOGI << "客户端 " << m_clientFd << " 的 POST 请求体中文件头处理成功，正在接收并保存文件内容...";
                                        break;
                                    }
                                    // 查找filename字段
                                    // 查找 strLine 是否包含 filename
                                    endIndex = strLine.find("filename"); // 查找 strLine 是否包含 filename
                                    if (endIndex != std::string::npos)
                                    {
                                        // 提取文件名
                                        strLine.erase(0, endIndex + std::string("filename=\"").size()); // 将真正 filename 前的所有字符删除
                                        for (int i = 0; strLine[i] != '\"'; ++i)
                                        {                                                         // 保存文件名
                                            requestStatus[m_clientFd].recvFileName += strLine[i]; // 将文件名保存到请求状态对象中
                                        }
                                        LOGI << "客户端 " << m_clientFd << " 的 POST 请求体中找到文件名字 " << requestStatus[m_clientFd].recvFileName << " ，继续处理文件头...";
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
                                if (endIndex != string::npos)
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
                                            if (endIndex != string::npos) // 如果找到了第二个 \r，写入数据截至到第二个 \r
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
                                ofs.write(requestStatus[m_clientFd].recvMsg.c_str(), saveLen); // 将数据写入文件
                                requestStatus[m_clientFd].recvMsg.erase(0, saveLen);           // 删除已写入的数据
                            }
                            ofs.close();
                        }
                        // 文件上传完成处理
                        if (requestStatus[m_clientFd].fileMsgStatus == FILE_COMPLATE)
                        {
                            // 设置响应消息的资源路径，在 HandleSend 中根据请求资源构建整个响应消息并发送
                            responseStatus[m_clientFd].bodyFileName = "/redirect"; // 设置响应体为重定向页面，表示文件上传完成后重定向到文件列表页面
                            // 完成后重置可读事件和可写事件，用于发送重定向回复报文
                            requestStatus[m_clientFd].status = HADNLE_COMPLATE;    // 将请求状态设置为处理完成
                            modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 添加写事件监听，准备发送响应数据
                            LOGI << "客户端 " << m_clientFd << " 的 POST 请求体处理完成，添加 Response 写事件，发送重定向报文刷新文件列表" << endl;
                            requestStatus.erase(m_clientFd); // 立即清掉请求态：operator[] 不会重置旧 status，留下 COMPLETE 会吞掉同连接的下一个请求
                            LOGI << "客户端 " << m_clientFd << " 的请求消息处理成功";
                            return;

                        }
                    }
                    else
                    {
                        // 非文件POST请求
                        responseStatus[m_clientFd].bodyFileName = "/redirect"; // 设置响应体为重定向页面，表示文件上传完成后重定向到文件列表页面
                        requestStatus[m_clientFd].status = HADNLE_COMPLATE;    // 将请求状态设置为处理完成
                        modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 添加写事件监听，准备发送响应数据
                        LOGE << "客户端 " << m_clientFd << " 的 POST 请求中接收到不能处理的数据，添加 Response 写事件，返回重定向到文件列表的报文";
                        requestStatus.erase(m_clientFd); // 立即清掉请求态：operator[] 不会重置旧 status，留下 COMPLETE 会吞掉同连接的下一个请求
                        LOGI << "客户端 " << m_clientFd << " 的请求消息处理成功";
                        return;

                    }
                }
            }
        }
    }

    // 请求处理完成后的清理工作
    if (requestStatus[m_clientFd].status == HADNLE_COMPLATE) // 如果请求处理完成
    {                                                        // 如果请求处理完成，将该套接字对应的请求删除
        LOGI << "客户端 " << m_clientFd << " 的请求消息处理成功";
        // 成功完成，删除请求状态（erase 内部已加锁）
        requestStatus.erase(m_clientFd);
    }
    else if (requestStatus[m_clientFd].status == HANDLE_ERROR)
    {
        // 错误处理: 关闭连接并清理资源
        // 请求处理错误，关闭该文件描述符，将该套接字对应的请求删除，从监听列表中删除该文件描述符
        LOGE << "客户端 " << m_clientFd << " 的请求消息处理失败，关闭连接";
        // 统一关闭流程：摘定时器、清状态表、摘 epoll、关套接字（含 TLS 会话）
        EventBase::closeConnection(m_epollFd, m_clientFd);
    }
};
// 处理发送数据事件
// 1.构建HTTP响应 2.发送响应数据 3.处理发送失败情况
void HandleSend::process()
{
    LOGI << "开始处理客户端 " << m_clientFd << " 的一个 HandleSend 事件" << endl;
    // 检查是否有等待处理的响应
    if (!responseStatus.contains(m_clientFd))
    {
        LOGI << "客户端 " << m_clientFd << " 没有要处理的响应消息";
        // 这里是 EPOLLONESHOT，必须重新挂上事件否则该连接永久收不到任何事件。
        // 只挂 EPOLLIN：此时没有待发数据，挂 EPOLLOUT 会立刻再次触发形成空转。
        modifyWaitFd(m_epollFd, m_clientFd, true, true, false); // 重新挂上 EPOLLIN 事件
        return;
    }
    // 整个文本文件读成字符串，失败返回空串（模板渲染的统一入口）
    auto readTextFile = [](const string &path) -> string
    {
        ifstream ifs(path.c_str(), ios::in | ios::binary); // 打开文件，二进制模式读取
        if (!ifs.is_open())
        {
            return string(); // 打开失败返回空串
        }
        return string((istreambuf_iterator<char>(ifs)),
                      istreambuf_iterator<char>()); // 读取文件内容到字符串并返回
    };
    // 把一段字符串当作 HTML 页面回包（用于登录/注册的提示页）
    auto replyHtmlText = [this](const string &html)
    {
        // 回复 HTML 文本
        Response &resp = responseStatus[m_clientFd];                                       // 获取当前客户端的响应状态对象
        resp.beforeBodyMsg = getStatusLine("HTTP/1.1", "200", "OK");                       // 构建状态行
        resp.msgBody = html;                                                               // 设置消息体为 HTML 文本
        resp.msgBodyLen = html.size();                                                     // 设置消息体长度
        resp.contentType = "text/html; charset=UTF-8";                                     // 设置内容类型为 HTML
        resp.beforeBodyMsg += getMessHeader(to_string(resp.msgBodyLen), resp.contentType); // 构建消息头
        resp.beforeBodyMsg += "\r\n";                                                      // 添加空行分隔状态行和消息体
        resp.beforeBodyMsgLen = resp.beforeBodyMsg.size();                                 // 设置状态行和消息头的总长度
        resp.bodyType = HTML_TYPE;                                                         // 设置消息体类型为 HTML
        resp.status = HANDLE_HEAD;                                                         // 设置响应状态为处理消息头
        resp.curStatusHasSenLen = 0;                                                       // 初始化已发送长度为 0
    };
    // 302 跳转，可附带 Set-Cookie
    auto replyRedirect = [this](const string &location, const string &cookie)
    {
        Response &resp = responseStatus[m_clientFd];                    // 获取当前客户端的响应状态对象
        resp.beforeBodyMsg = getStatusLine("HTTP/1.1", "302", "Found"); // 构建状态行，设置状态码为 302
        resp.beforeBodyMsg += getMessHeader("0", "", location);         // 构建消息头，设置 Content-Length 为 0，Content-Type 为空，Location 为重定向地址
        if (!cookie.empty())                                            // 如果 cookie 不为空，添加 Set-Cookie 头
        {
            resp.beforeBodyMsg += "Set-Cookie: " + cookie + "\r\n"; // 添加 Set-Cookie 头
        }
        resp.beforeBodyMsg += "\r\n";                      // 添加空行分隔状态行和消息头
        resp.beforeBodyMsgLen = resp.beforeBodyMsg.size(); // 设置状态行和消息头的总长度
        resp.bodyType = EMPTY_TYPE;                        // 设置消息体类型为空
        resp.status = HANDLE_HEAD;                         // 设置响应状态为处理消息头
        resp.curStatusHasSenLen = 0;                       // 初始化已发送长度为 0
    };
    // 以 text/plain 回一段文本（上传接口用，客户端解析比 HTML 简单得多）
    auto replyPlainText = [this](const std::string &text)
    {
        Response &resp = responseStatus[m_clientFd];                                            // 获取当前客户端的响应状态对象
        resp.beforeBodyMsg = getStatusLine("HTTP/1.1", "200", "OK");                            // 构建状态行，设置状态码为 200
        resp.msgBody = text;                                                                    // 设置消息体为文本内容
        resp.msgBodyLen = text.size();                                                          // 设置消息体长度
        resp.contentType = "text/plain; charset=UTF-8";                                         // 设置内容类型为纯文本
        resp.beforeBodyMsg += getMessHeader(std::to_string(resp.msgBodyLen), resp.contentType); // 构建消息头，设置 Content-Length 和 Content-Type
        resp.beforeBodyMsg += "\r\n";                                                           // 添加空行分隔状态行和消息头
        resp.beforeBodyMsgLen = resp.beforeBodyMsg.size();                                      // 设置状态行和消息头的总长度
        resp.bodyType = HTML_TYPE;                                                              // 这里的 HTML_TYPE 表示"从 msgBody 用 send 发送"
        resp.status = HANDLE_HEAD;                                                              // 设置响应状态为处理消息头
        resp.curStatusHasSenLen = 0;                                                            // 初始化已发送长度为 0
    };
    // 方法不允许时的空响应体回包（405 + Allow），必须带 Content-Length: 0 让客户端正常收包结束
    auto replyMethodNotAllowed = [this](const std::string &allow)
    {
        Response &resp = responseStatus[m_clientFd];
        resp.beforeBodyMsg = getStatusLine("HTTP/1.1", "405", "Method Not Allowed");
        resp.beforeBodyMsg += "Allow: " + allow + "\r\n";
        resp.beforeBodyMsg += "Content-Length: 0\r\n";
        resp.beforeBodyMsg += "Connection: keep-alive\r\n";
        resp.beforeBodyMsg += "\r\n";
        resp.beforeBodyMsgLen = resp.beforeBodyMsg.size();
        resp.bodyType = EMPTY_TYPE;
        resp.status = HANDLE_HEAD;
        resp.curStatusHasSenLen = 0;
        resp.msgBodyLen = 0;
    };
    // 带状态码的纯文本回包（401 等接口错误用），Content-Length 与实际消息体一致
    auto replyTextStatus = [this](int code, const std::string &reason, const std::string &text)
    {
        Response &resp = responseStatus[m_clientFd];
        resp.beforeBodyMsg = getStatusLine("HTTP/1.1", std::to_string(code), reason);
        resp.msgBody = text;
        resp.msgBodyLen = text.size();
        resp.contentType = "text/plain; charset=UTF-8";
        resp.beforeBodyMsg += getMessHeader(std::to_string(resp.msgBodyLen), resp.contentType);
        resp.beforeBodyMsg += "\r\n";
        resp.beforeBodyMsgLen = resp.beforeBodyMsg.size();
        resp.bodyType = HTML_TYPE;
        resp.status = HANDLE_HEAD;
        resp.curStatusHasSenLen = 0;
    };

    // 状态1：初始化响应
    if (responseStatus[m_clientFd].status == HANDLE_INIT)
    {
        // 解析请求类型和文件名
        string opera, filename;
        if (responseStatus[m_clientFd].bodyFileName == "/")
        {
            // 根目录请求
            opera = "/";
        }
        else if (responseStatus[m_clientFd].bodyFileName.empty())
        {
            // 空路径直接按重定向处理：否则下面 size() - 1 会下溢，substr 抛异常
            opera = "redirect";
        }
        else
        {
            // 如果不是访问根目录，根据/对URL中路径 进行分隔，找到要执行的操作和操作文件
            int i = 1;
            while (i < (int)responseStatus[m_clientFd].bodyFileName.size() &&
                   responseStatus[m_clientFd].bodyFileName[i] != '/') // 查找第一个斜杠
            {
                ++i;
            }
            // 只有一段的路径（例如 /login、/register、/logout）也是合法操作：
            // 原来用 i < size()-1 判断，这类路径的 i 恰好等于 size()，会被当成
            // "操作+文件名格式不完整"而落到 redirect 分支 —— 结果是 POST /login
            // 走的是通用重定向，Set-Cookie 发不出去，登录形同失效。
            // 这里改成：整段作为操作名，文件名为空。
            if (i >= (int)responseStatus[m_clientFd].bodyFileName.size()) // 形如 "/x" 这类路径，只有操作没有文件名
            {
                opera = responseStatus[m_clientFd].bodyFileName.substr(1); // 去掉开头的斜杠，得到操作名
                filename = "";                                             // 文件名为空
            }
            else if (i > 1 && i < (int)responseStatus[m_clientFd].bodyFileName.size() - 1) // 形如 "/x/y" 这类路径，既有操作又有文件名
            {
                opera = responseStatus[m_clientFd].bodyFileName.substr(1, i - 1); // 去掉开头的斜杠，得到操作名
                filename = urlDecode(responseStatus[m_clientFd].bodyFileName.substr(i + 1), false); // 路径里的中文/空格被浏览器百分号编码，这里解码回真实文件名
            }
            else
            {
                // 形如 "//x" 这类异常路径，仍按重定向处理
                opera = "redirect";
            }
        }
        // 根据请求类型构造响应
        // 文件列表请求
                // 首页 "/" 与旧的 "/filelist" 都指向文件列表，必须先登录：
        // 否则直接输根路径就能把 filedir 里所有文件看一遍，登录形同虚设
        if (opera == "/" || opera == "filelist")
        {
            std::string curUser;
            if (!validateSession(responseStatus[m_clientFd].sessionToken, curUser))
            {
                LOGI << "客户端 " << m_clientFd << " 未登录访问文件列表，跳转登录页";
                replyRedirect("/login", "");
            }
            else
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
                responseStatus[m_clientFd].bodyType = HTML_TYPE;   // 设置消息体的类型为 HTML
                responseStatus[m_clientFd].status = HANDLE_HEAD;   // 设置状态为处理消息头
                responseStatus[m_clientFd].curStatusHasSenLen = 0; // 设置当前已发送的数据长度为0
                LOGI << "客户端 " << m_clientFd << " 的响应消息用来返回文件列表页面，状态行和消息体已构建完成" << endl;
            }
        }
        else if (opera == "download")
        {
            // 下载接口要求登录：未登录或会话失效统一跳转登录页
            string dlUser;
            if (!validateSession(responseStatus[m_clientFd].sessionToken, dlUser))
            {
                LOGI << "客户端 " << m_clientFd << " 未登录访问下载，跳转登录页";
                replyRedirect("/login", "");
            }
            else
            {
            // 原有处理逻辑
            // 文件下载请求
            // 先校验文件名，防止 ../ 路径穿越读取项目外的任意文件
            responseStatus[m_clientFd].beforeBodyMsg = getStatusLine("HTTP/1.1", "200", "OK");
            // 把请求路径规整到 filedir 之下：任何用 ../ 跳到目录外的请求一律拒绝
            string fullPath;
            if (!resolveUnderRoot("filedir", filename, fullPath)) // 如果解析失败，说明请求路径越界
            {
                LOGE << "客户端 " << m_clientFd << " 请求了越界路径，已拒绝：" << filename; // 记录错误日志，表示客户端请求了越界路径，已拒绝
                responseStatus[m_clientFd] = Response();                                    // 重置Response
                responseStatus[m_clientFd].bodyFileName = "/redirect";                      // 重定向回文件列表
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true);                      // 重置写事件
                return;
            }
            // 打开文件信息
            responseStatus[m_clientFd].fileMsgFd = open(fullPath.c_str(), O_RDONLY); // 以只读方式打开文件
            if (responseStatus[m_clientFd].fileMsgFd == -1)                          // 如果文件打开失败，返回重定向
            {
                // 文件打开失败，返回重定向
                LOGE << "客户端 " << m_clientFd << " 的请求消息要下载文件 " << filename << " ，但是文件打开失败，退出当前函数，重新进入用于返回重定向报文，重定向到文件列表";
                responseStatus[m_clientFd] = Response();               // 重置Response
                responseStatus[m_clientFd].bodyFileName = "/redirect"; // 重定向回文件列表
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 重置写事件
                return;
            }
            else
            {
                // 获取文件信息
                struct stat fileStat;                                   // 定义文件状态结构体
                fstat(responseStatus[m_clientFd].fileMsgFd, &fileStat); // 获取文件状态信息
                long long total = fileStat.st_size;
                // 解析 Range：决定整份发送（200）还是区间发送（206）
                long long start = 0; // Range 起点
                long long end = total - 1;
                RangeResult range = parseRange(responseStatus[m_clientFd].rangeHeader, total, start, end); // 解析 Range 头部
                // 起点越界，按 RFC 回 416，并告知真实长度
                if (range == RANGE_BAD)
                {
                    responseStatus[m_clientFd].beforeBodyMsg = getStatusLine("HTTP/1.1", "416", "Range Not Satisfiable"); // 构建状态行，设置状态码为 416
                    responseStatus[m_clientFd].beforeBodyMsg += "Content-Range: bytes */" + to_string(total) + "\r\n";    // 构建 Content-Range 头部，告知客户端文件的总长度
                    responseStatus[m_clientFd].beforeBodyMsg += "Content-Length: 0\r\n";
                    responseStatus[m_clientFd].beforeBodyMsg += "Connection: keep-alive\r\n";
                    responseStatus[m_clientFd].beforeBodyMsg += "Accept-Ranges: bytes\r\n";                               // 构建 Accept-Ranges 头部，告知客户端支持字节范围请求
                    responseStatus[m_clientFd].beforeBodyMsg += "\r\n";                                                   // 添加空行分隔状态行和消息头
                    responseStatus[m_clientFd].beforeBodyMsgLen = responseStatus[m_clientFd].beforeBodyMsg.size();        // 设置状态行和消息头的总长度
                    responseStatus[m_clientFd].bodyType = EMPTY_TYPE;                                                     // 设置消息体类型为空
                    responseStatus[m_clientFd].status = HANDLE_HEAD;                                                      // 设置响应状态为处理消息头
                    responseStatus[m_clientFd].curStatusHasSenLen = 0;                                                    // 设置当前已发送的数据长度为0
                    responseStatus[m_clientFd].msgBodyLen = 0;
                    close(responseStatus[m_clientFd].fileMsgFd);                                                          // 关闭文件描述符，释放资源
                    responseStatus[m_clientFd].fileMsgFd = -1;                                                            // 重置文件描述符，表示文件已关闭
                    LOGW << "Range 越界，回 416：" << responseStatus[m_clientFd].rangeHeader;                             // 记录警告日志，表示 Range 越界，回 416
                }
                else
                {
                    long long count = end - start + 1;  // 计算要发送的字节数
                    bool partial = (range == RANGE_OK); // 判断是否是区间请求

                    responseStatus[m_clientFd].sendOffset = start;                 // 设置发送偏移量为 Range 起点
                    responseStatus[m_clientFd].sendCount = count;                  // 设置发送字节数为 Range 长度
                    responseStatus[m_clientFd].msgBodyLen = (unsigned long)count;  // 设置消息体长度为 Range 长度
                    responseStatus[m_clientFd].contentType = mimeTypeOf(filename); // 设置内容类型为文件的 MIME 类型

                    // 状态行：区间请求用 206，否则 200
                    responseStatus[m_clientFd].beforeBodyMsg =
                        partial ? getStatusLine("HTTP/1.1", "206", "Partial Content")
                                : getStatusLine("HTTP/1.1", "200", "OK"); // 设置状态行，区间请求用 206，否则 200

                    responseStatus[m_clientFd].beforeBodyMsg += "Content-Type: " + responseStatus[m_clientFd].contentType + "\r\n";
                    responseStatus[m_clientFd].beforeBodyMsg += "Content-Length: " + to_string(count) + "\r\n";
                    responseStatus[m_clientFd].beforeBodyMsg += "Accept-Ranges: bytes\r\n"; // 告知客户端支持字节范围请求
                    if (partial)
                    {
                        responseStatus[m_clientFd].beforeBodyMsg += "Content-Range: bytes " + to_string(start) +
                                                                    "-" + to_string(end) +
                                                                    "/" + to_string(total) + "\r\n"; // 告知客户端当前返回的字节范围和总长度
                    }
                    responseStatus[m_clientFd].beforeBodyMsg += "Connection: keep-alive\r\n"; // 告知客户端保持连接

                    // 加入一个空行
                    responseStatus[m_clientFd].beforeBodyMsg += "\r\n";                                            // 添加空行分隔状态行和消息头
                    responseStatus[m_clientFd].beforeBodyMsgLen = responseStatus[m_clientFd].beforeBodyMsg.size(); // 设置状态行和消息头的总长度

                    responseStatus[m_clientFd].bodyType = FILE_TYPE;   // 设置消息体类型为文件
                    responseStatus[m_clientFd].status = HANDLE_HEAD;   // 设置响应状态为处理消息头
                    responseStatus[m_clientFd].curStatusHasSenLen = 0; // 设置当前已发送的数据长度为0

                    LOGI << "客户端 " << m_clientFd << " 下载 " << filename
                         << " 区间 [" << start << ", " << end << "]/" << total
                         << (partial ? " （断点）" : " （整份）"); // 记录日志，表示客户端下载文件的区间和总长度，以及是否是断点续传
                }
            }
            }
        }
        // 客户端实际请求的是 /upload/status，按"操作/子路径"解析后 opera="upload"、
        // filename="status"，所以这里要同时认两种写法（/upload_status 是旧写法）
        else if (opera == "upload_status" || (opera == "upload" && filename == "status"))
        {
            // 断点查询接口要求登录：未登录回 401 纯文本
            string stUser;
            if (!validateSession(responseStatus[m_clientFd].sessionToken, stUser))
            {
                LOGW << "客户端 " << m_clientFd << " 未登录查询上传进度，已拒绝";
                replyTextStatus(401, "Unauthorized", "未登录");
            }
            else
            {
            // 原有处理逻辑
            // GET /upload/status?hash=xxx —— 客户端续传前先问哪些区间已经收到
            string hash = queryValue(responseStatus[m_clientFd].rawQuery, "hash"); // 从查询字符串中获取 hash 参数
            // 返回已收到的区间列表，客户端据此挑空洞继续传（支持乱序与并发）
            string ranges = UploadManager::instance().receivedRanges(hash);    // 获取已收到的区间列表
            replyPlainText(ranges);                                            // 回复纯文本，内容是已收到的区间列表
            LOGI << "查询上传进度 hash=" << hash << " → \"" << ranges << "\""; // 记录日志，表示查询上传进度的 hash 值和返回的区间列表
            }
        }
        else if (opera == "upload" && filename == "abort") // POST/DELETE /upload/abort?hash=xxx —— 取消上传清掉服务端断点
        {
            if (responseStatus[m_clientFd].requestMethod != "POST" &&
                responseStatus[m_clientFd].requestMethod != "DELETE")
            {
                // GET 是安全方法，不允许改服务端状态：返回 405 并告知可用方法
                replyMethodNotAllowed("POST, DELETE");
                LOGE << "客户端 " << m_clientFd << " 用 " << responseStatus[m_clientFd].requestMethod
                     << " 调用 /upload/abort，已拒绝（需 POST 或 DELETE）";
            }
            else
            {
                string abUser;
                if (!validateSession(responseStatus[m_clientFd].sessionToken, abUser))
                {
                    replyTextStatus(401, "Unauthorized", "未登录");
                    LOGW << "客户端 " << m_clientFd << " 未登录调用 /upload/abort，已拒绝";
                }
                else
                {
                    string hash = queryValue(responseStatus[m_clientFd].rawQuery, "hash"); // 取查询串里的 hash 参数
                    if (!hash.empty())
                    {
                        UploadManager::instance().abort(hash); // 删掉 .part/.meta/.ranges 三件套
                    }
                    replyPlainText("OK"); // 回纯文本确认
                    LOGI << "取消上传，清理断点 hash=" << hash;
                }
            }
        }
        else if (opera == "upload_result") // 处理上传结果
        {
            // POST /upload 的结果：一行纯文本，客户端只看开头是 OK 还是 ERR
            string body = (responseStatus[m_clientFd].authOk ? "OK " : "ERR ") +
                          responseStatus[m_clientFd].authMsg + "\n"; // 构建响应体，开头是 OK 或 ERR，后面跟着认证消息
            replyPlainText(body);                                    // 回复纯文本，内容是上传结果
        }
        else if (opera == "delete")
        {
            if (responseStatus[m_clientFd].requestMethod != "POST" &&
                responseStatus[m_clientFd].requestMethod != "DELETE")
            {
                // 删除属于非安全操作，GET 调用一律拒绝，要求改用 POST 或 DELETE
                replyMethodNotAllowed("POST, DELETE");
                LOGE << "客户端 " << m_clientFd << " 用 " << responseStatus[m_clientFd].requestMethod
                     << " 调用 /delete，已拒绝（需 POST 或 DELETE）";
            }
            else
            {
                string delUser;
                if (!validateSession(responseStatus[m_clientFd].sessionToken, delUser))
                {
                    LOGW << "客户端 " << m_clientFd << " 未登录尝试删除 " << filename << "，跳转登录页";
                    replyRedirect("/login", "");
                }
                else
                {
                    // 在本地删除文件
                    // 先校验文件名，防止 ../ 路径穿越删除项目外的任意文件
                    string delPath;
                    int ret = -1;                                       //
                    if (resolveUnderRoot("filedir", filename, delPath)) // 解析文件路径
                    {
                        ret = remove(delPath.c_str()); // 删除文件
                    }
                    else
                    {
                        LOGE << "客户端 " << m_clientFd << " 尝试删除越界路径，已拒绝：" << filename;
                    }
                    if (ret != 0)
                    {
                        LOGE << "客户端 " << m_clientFd << " 的请求消息要删除文件 " << filename << " 但是文件删除失败";
                    }
                    else
                    {
                        LOGI << "客户端 " << m_clientFd << " 的请求消息要删除文件 " << filename << " 且文件删除成功";
                    }
                    // 不管文件删除是否成功，都要重定向到文件列表页面
                    responseStatus[m_clientFd] = Response();               // 重置Response
                    responseStatus[m_clientFd].bodyFileName = "/redirect"; // 设置为重定向报文
                    LOGI << "客户端 " << m_clientFd << " 的请求消息处理完成，发送重定向报文";
                    // 重置EPOLLONESHOT，之后直接退出函数，使得可以再次进入函数重新构建文件列表的响应消息
                    modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 重置写事件
                    return;
                }
            }
        }
        else if (opera == "login" || opera == "register")
        {
            // GET 返回表单页；POST 的校验已在 HandleRecv 里完成，这里只管回包
            if (!responseStatus[m_clientFd].authRequest) // 如果不是认证请求
            {
                string page = readTextFile("html/" + opera + ".html"); // 读取登录或注册页面的 HTML 文件
                if (page.empty())                                      // 如果读取失败，返回重定向到根目录
                {
                    replyRedirect("/", ""); // 回复 302 重定向到根目录
                }
                else
                {
                    // 正常 GET 没有错误信息，两个占位符清空，
                    // 别把 <!--error--> 这类注释原样发给浏览器
                    replaceOnce(page, "<!--error-->", "");          // 清空错误信息占位符
                    replaceOnce(page, "<!--username_value-->", ""); // 清空用户名占位符
                    replyHtmlText(page);                            // 回复 HTML 页面
                }
            }
            else if (responseStatus[m_clientFd].authOk) // 如果认证成功
            {
                // 登录成功跳首页并下发会话 Cookie；注册成功跳登录页
                string location = (opera == "login") ? "/" : "/login";         // 根据操作类型设置重定向地址，登录成功跳首页，注册成功跳登录页
                replyRedirect(location, responseStatus[m_clientFd].setCookie); // 回复 302 重定向到首页或登录页，并设置 Cookie
                LOGI << "客户端 " << m_clientFd << " 的 " << opera
                     << " 提交成功，用户 " << responseStatus[m_clientFd].authUser;
            }
            else
            {
                // 失败：把对应的表单页读出来，把错误和已填的用户名注进去。
                // 原来这里回的是一个裸 <h2> 页面，风格跟登录页完全不搭，
                // 而且用户填过的用户名也丢了，得重新点链接再填一遍。
                const string pagePath = "html/" + opera + ".html"; // 构建登录或注册页面的路径
                string page = readTextFile(pagePath);              // 读取登录或注册页面的 HTML 文件

                if (page.empty()) // 如果读取失败，返回一个简单的错误页面
                {
                    // 模板缺失时的兜底，保证错误信息不会丢
                    page = "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
                           "<title>操作失败</title></head>"
                           "<body style=\"font-family:sans-serif;padding:2rem\">"
                           "<h2 style=\"color:#c00\">" +
                           htmlEscape(responseStatus[m_clientFd].authMsg) + "</h2>"
                                                                            "<p><a href=\"/login\">返回登录</a> &nbsp;|&nbsp; "
                                                                            "<a href=\"/register\">去注册</a> &nbsp;|&nbsp; "
                                                                            "<a href=\"/\">返回文件列表</a></p></body></html>";
                }
                else
                {
                    // 如果读取成功，替换错误信息占位符
                    replaceOnce(page, "<!--error-->",
                                "<div class=\"err\">" +
                                    htmlEscape(responseStatus[m_clientFd].authMsg) + "</div>");
                }
                replyHtmlText(page); // 回复 HTML 页面，内容是登录或注册页面，包含错误信息
            }
        }
        else if (opera == "logout")
        {
            // 注销：删服务端会话，同时让浏览器清掉 Cookie
            destroySession(responseStatus[m_clientFd].sessionToken);            // 销毁服务端会话
            replyRedirect("/login", "sessionid=; Path=/; Max-Age=0; HttpOnly"); // 回复 302 重定向到登录页，并清除 Cookie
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
            sentLen = responseStatus[m_clientFd].curStatusHasSenLen; // 获取当前已发送的数据长度
            // 发送消息首部和状态行
            sentLen = connWrite(m_clientFd, responseStatus[m_clientFd].beforeBodyMsg.c_str() + sentLen, responseStatus[m_clientFd].beforeBodyMsgLen - sentLen);

            // 处理发送结果
            if (sentLen == -1)
            {
                if (errno != EAGAIN)
                {
                    // 非EAGAIN错误表示发送失败
                    // 如果不是缓冲区满，设置发送失败状态，并退出循环
                    responseStatus[m_clientFd].status = HANDLE_ERROR;
                    LOGE << "发送响应体和消息首部时返回 -1 (errno = " << errno << ")";
                    continue; // 交给下方 HANDLE_ERROR 清理分支统一关连接
                }
                // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发
                break; // EAGAIN错误等待下次继续发送
            }
            // 更新已发送数据长度
            responseStatus[m_clientFd].curStatusHasSenLen += sentLen;
            // 只要真的发出去了字节就续期空闲超时。
            // 不续期的话，一次大文件发送要分很多轮 EPOLLOUT 才发得完，
            // 中途一旦超过 -i 空闲超时就被定时器掐断，
            // 客户端会看到响应体只收到一半（表现为"分片不完整"）。
            if (sentLen > 0) // 如果发送成功，续期空闲超时
            {
                touchConnTimer(m_clientFd); // 续期空闲超时，避免大文件发送中途被定时器掐断
            }

            if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].beforeBodyMsgLen) // 判断是否发送完成
            {
                responseStatus[m_clientFd].status = HANDLE_BODY;   // 设置为正在处理消息体的状态
                responseStatus[m_clientFd].curStatusHasSenLen = 0; // 设置已经发送的数据长度为 0
                LOGI << "客户端 " << m_clientFd << " 响应消息的状态行和消息首部发送完成，正在发送消息体...";
            }
            // 如果发送的是文件，输出提示信息
            if (responseStatus[m_clientFd].bodyType == FILE_TYPE) // 如果消息体类型是文件
            {
                LOGI << "客户端 " << m_clientFd << " 请求的是文件，开始发送文件 " << responseStatus[m_clientFd].bodyFileName << " ...";
            }
        }
        // 检查是否发送完成
        if (responseStatus[m_clientFd].status == HANDLE_BODY)
        {
            // 根据是否发送完成
            if (responseStatus[m_clientFd].bodyType == HTML_TYPE)
            {
                // 消息体为 HTML 页面时的发送方法
                sentLen = responseStatus[m_clientFd].curStatusHasSenLen;                                                                                // 获取当前已发送的数据长度
                sentLen = connWrite(m_clientFd, responseStatus[m_clientFd].msgBody.c_str() + sentLen, responseStatus[m_clientFd].msgBodyLen - sentLen); // 发送消息体
                if (sentLen == -1)
                {
                    if (errno != EAGAIN)
                    { // 非EAGAIN错误表示发送失败
                        // 如果不是缓冲区满，设置发送失败状态，并退出循环
                        responseStatus[m_clientFd].status = HANDLE_ERROR;
                        LOGE << "发送 HTML 消息体时返回 -1 (errno = " << errno << ")";
                        continue; // 交给下方 HANDLE_ERROR 清理分支统一关连接
                    }
                    // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发送
                    break; // EAGAIN错误等待下次继续发送
                }
                // 更新已发送数据长度
                responseStatus[m_clientFd].curStatusHasSenLen += sentLen;

                // 只要真的发出去了字节就续期空闲超时。
                // 不续期的话，一次大文件发送要分很多轮 EPOLLOUT 才发得完，
                // 中途一旦超过 -i 空闲超时就被定时器掐断，
                // 客户端会看到响应体只收到一半（表现为"分片不完整"）。
                if (sentLen > 0)
                {
                    touchConnTimer(m_clientFd);
                }
                // 如果数据已经发送完成，将状态设置为发送消息体
                if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].msgBodyLen)
                {
                    responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为正在处理消息体的状态
                    responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0
                    LOGI << "客户端 " << m_clientFd << " 请求的是 HTML 文件，文件发送成功";
                    continue; // 不能 break：要回到循环顶部走下方「发送完毕后的清理工作」
                }
            }
            // 检查是否发送完成
            if (responseStatus[m_clientFd].status == HANDLE_BODY)
            {
                // 根据是否发送完成
                if (responseStatus[m_clientFd].bodyType == HTML_TYPE) // 如果消息体类型是 HTML
                {
                    // 消息体为 HTML 页面时的发送方法
                    sentLen = responseStatus[m_clientFd].curStatusHasSenLen;                                                                                // 获取当前已发送的数据长度
                    sentLen = connWrite(m_clientFd, responseStatus[m_clientFd].msgBody.c_str() + sentLen, responseStatus[m_clientFd].msgBodyLen - sentLen); // 发送消息体
                    if (sentLen == -1)
                    {
                        if (errno != EAGAIN)
                        {
                            // 如果不是缓冲区满，设置发送失败状态，并退出循环
                            responseStatus[m_clientFd].status = HANDLE_ERROR;
                            LOGE << "发送 HTML 消息体时返回 -1 (errno = " << errno << ")";
                            continue; // 交给下方 HANDLE_ERROR 清理分支统一关连接
                        }

                        // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发送
                        break;
                    }
                    responseStatus[m_clientFd].curStatusHasSenLen += sentLen; // 更新已发送数据长度

                    // 有进展就续期空闲超时（同上：大响应体要分多轮发送）
                    if (sentLen > 0) // 如果发送成功，续期空闲超时
                    {
                        touchConnTimer(m_clientFd);
                    }

                    // 如果数据已经发送完成，将状态设置为发送消息体
                    if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].msgBodyLen)
                    {
                        responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为正在处理消息体的状态
                        responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0
                        LOGI << "客户端 " << m_clientFd << " 请求的是 HTML 文件，文件发送成功";
                        continue; // 不能 break：要回到循环顶部走下方「发送完毕后的清理工作」
                    }
                }
                else if (responseStatus[m_clientFd].bodyType == FILE_TYPE)
                {
                    // 获取已经发送的字节数，用来控制下面函数从那个地方开始发送
                    sentLen = responseStatus[m_clientFd].curStatusHasSenLen;

                    // 文件响应体发送：起点要加上 Range 的 sendOffset，
                    // 否则 206 响应会把整个文件从头再发一遍
                    off_t fileOffset = (off_t)(responseStatus[m_clientFd].sendOffset + sentLen);
                    sentLen = connSendFile(m_clientFd, responseStatus[m_clientFd].fileMsgFd,
                                           &fileOffset, responseStatus[m_clientFd].msgBodyLen - (size_t)sentLen);
                    if (sentLen == -1)
                    {
                        if (errno != EAGAIN)
                        {
                            // 如果不是缓冲区满，设置发送失败状态
                            responseStatus[m_clientFd].status = HANDLE_ERROR;
                            LOGE << "发送文件时返回 -1 (errno = " << errno << ")";
                            continue; // 交给下方 HANDLE_ERROR 清理分支统一关连接
                        }
                        // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发送
                        break;
                    }

                    // 累加已经发送的数据长度
                    responseStatus[m_clientFd].curStatusHasSenLen += sentLen;

                    // 文件体是分很多轮才发完的，每轮有进展就续期空闲超时，
                    // 否则慢速链路上的大文件会在途中被定时器掐断
                    if (sentLen > 0)
                    {
                        touchConnTimer(m_clientFd);
                    }

                    // 文件发送完成之后，重置 Response 为访问根目录的响应，向客户端传递文件列表
                    if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].msgBodyLen)
                    {
                        responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为事件处理完成
                        responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0

                        LOGI << "客户端 " << m_clientFd << " 请求的文件发送完成";
                        continue; // 不能 break：要回到循环顶部走下方「发送完毕后的清理工作」
                    }
                }
                else if (responseStatus[m_clientFd].bodyType == EMPTY_TYPE)
                { // 空响应体
                    // 消息体为空时直接进入下个状态，目前用于重定向报文的消息体发送
                    responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为事件处理完成
                    responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0
                    LOGI << "客户端 " << m_clientFd << " 的重定向报文发送成功";
                    continue; // 不能 break：要回到循环顶部走下方「发送完毕后的清理工作」
                }
            }

            // 错误处理
            if (responseStatus[m_clientFd].status == HANDLE_ERROR)
            { // 如果是出错状态，退出 while 处理
                continue;
            }
        }
        // 发送完毕之后的清理工作
        if (responseStatus[m_clientFd].status == HADNLE_COMPLATE)
        {
            // 先记下待关闭的文件描述符，再删表项：
            // 顺序反了的话 erase 之后 operator[] 会默认构造一个新 Response，
            // 再去读它的 bodyType 属于未定义行为（原实现就有这个坑）
            int fileFd = (responseStatus[m_clientFd].bodyType == FILE_TYPE)
                             ? responseStatus[m_clientFd].fileMsgFd
                             : -1; // 记录待关闭的文件描述符

            responseStatus.erase(m_clientFd); // erase 内部已加锁

            if (fileFd != -1)
            {
                close(fileFd);
            }
            modifyWaitFd(m_epollFd, m_clientFd, true, true, false); // 不再监听写事件
            touchConnTimer(m_clientFd);                             // 续期空闲超时，避免大文件发送中途被定时器掐断
            LOGI << "客户端 " << m_clientFd << " 的响应报文发送成功";
            return; // 重新挂好 EPOLLIN 后结束，等同一连接上的下一个请求
        }
        else if (responseStatus[m_clientFd].status == HANDLE_ERROR)
        {
            // 错误处理: 关闭连接并清理资源
            // 先释放占用的文件描述符，再走统一关闭流程（含 TLS 会话销毁）
            if (responseStatus[m_clientFd].bodyType == FILE_TYPE &&
                responseStatus[m_clientFd].fileMsgFd > 0) // 如果消息体类型是文件且文件描述符有效
            {
                close(responseStatus[m_clientFd].fileMsgFd);
            }
            EventBase::closeConnection(m_epollFd, m_clientFd); // 关闭连接并清理资源
            LOGE << "客户端 " << m_clientFd << " 的响应报文发送失败，连接已关闭";
            return; // 连接已关闭，结束
        }
    // 还没发完（EAGAIN）：继续监听写事件并重新武装 ONESHOT，等下次 EPOLLOUT 接着发
    modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
    return;

        // 文件描述符已在上面的成功/失败分支里关闭，这里不再重复处理
        // （原实现在 erase 之后读 bodyType，属于未定义行为）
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
    responseStatus[m_clientFd].responseHttpVersion = httpVersion; // 记录 HTTP 版本
    responseStatus[m_clientFd].responseStatusCode = statusCode;   // 记录状态码
    responseStatus[m_clientFd].responseStatusDes = statusDes;     // 记录状态描述
    // 构建状态行
    statusLine = httpVersion + " ";   // 添加 HTTP 版本
    statusLine += statusCode + " ";   // 添加状态码
    statusLine += statusDes + "\r\n"; // 添加状态描述和换行符
    return statusLine;                // 返回构建好的状态行字符串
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
    // 当前登录态：顶部导航据此显示"登录/注册"或"用户名 + 退出"
    string loginUser;
    bool logged = validateSession(responseStatus[m_clientFd].sessionToken, loginUser);
    // 读取HTML模板文件（构建页面）
    ifstream fileListStream("html/filelist.html", ios::in);
    // 模板打不开时必须提前返回：原实现的 while(1) + getline 在流失效后
    // 永远等不到结束标记，会把处理线程卡死在这里
    if (!fileListStream.is_open()) // 如果文件列表模板打不开，回退到最小页面
    {
        LOGE << "文件列表模板 html/filelist.html 打开失败，回退到最小页面";
        fileListHtml = "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
                       "<title>文件列表</title></head>"
                       "<body style=\"font-family:sans-serif;padding:2rem\">"
                       "<h3>文件列表</h3><p>模板文件缺失，无法渲染列表。</p></body></html>";
        return;
    }
    string tempLine;
    // 复制模板文件开始部分（filelist_label 注释之前的语句）
    bool labelFound = false;
    while (getline(fileListStream, tempLine))
    {
        // 去除行首尾的空白字符
        tempLine = trimCopy(tempLine);
        if (trimCopy(tempLine) == "<!--filelist_label-->") // 如果找到了文件列表标签，跳出循环
        {
            labelFound = true; // 标记找到了文件列表标签
            break;
        }
        fileListHtml += tempLine + "\n"; // 复制模板文件开始部分到输出参数
    }
    if (!labelFound) // 判断 是否找到了文件列表标签
    {
        // 占位行被删掉时也要能收尾，否则页面会砍在半截
        LOGE << "文件列表模板缺少 <!--filelist_label--> 占位行，列表无法插入";
    }
    // 插入文件列表内容
    if (fileVec.empty()) // 如果文件列表为空，插入提示信息
    {
        fileListHtml += "                <tr><td class=\"empty\" colspan=\"3\">filedir 目录为空，暂无文件</td></tr>\n"; // 插入提示信息
    }
    else
    {
        for (const auto &filename : fileVec)
        {
            // 文件大小：stat 取不到就留空，不影响整行渲染
            string sizeText;                                                            // 存储文件大小的字符串
            struct stat st;                                                             // 定义文件状态结构体
            if (stat(("filedir/" + filename).c_str(), &st) == 0 && S_ISREG(st.st_mode)) // 如果文件存在且是普通文件
            {
                sizeText = humanSize((long long)st.st_size); // 将文件大小转换为人类可读的格式
            }
            const string shown = htmlEscape(filename); // 显示用：HTML 转义，防止 XSS 攻击
            const string urlName = htmlEscape(urlEncodePathSegment(filename)); // 链接用：先把中文/空格/#/% 百分号编码，再 HTML 转义
            fileListHtml += "                <tr><td class=\"name\">" + shown +
                            "</td><td class=\"size\">" + sizeText +
                            "</td><td class=\"ops\"><a href=\"download/" + urlName +
                            "\">下载</a><form class=\"del-form\" method=\"post\" action=\"delete/" + urlName +
                            "\" onsubmit=\"return confirm('确认删除该文件吗？');\"><button type=\"submit\" class=\"del\">删除</button></form></td></tr>\n"; // 删除改为 POST 表单，符合 GET 安全语义
        }
    }

    // 将文件列表注释后的语句加入后面
    while (getline(fileListStream, tempLine)) // 继续读取模板文件的剩余部分
    {
        fileListHtml += tempLine + "\n"; // 复制模板文件剩余部分到输出参数
    }
    string nav; // 存储顶部导航栏的 HTML
    if (logged)
    {
        nav = "<span class=\"user\">" + htmlEscape(loginUser) + "</span>"
                                                                "<a href=\"/logout\">退出</a>"; // 生成顶部导航栏的 HTML，显示登录用户和退出链接
    }
    else
    {
        nav = "<a href=\"/login\">登录</a><a href=\"/register\">注册</a>"; // 生成顶部导航栏的 HTML，显示登录和注册链接
    }
    replaceOnce(fileListHtml, "<!--nav_right-->", nav); // 替换顶部导航栏占位符为实际内容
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
    // opendir 失败时 readdir(nullptr) 会直接段错误，必须先判
    if (dir == nullptr)
    {
        LOGE << "目录打开失败，无法列出文件：" << dirName;
        return;
    }
    struct dirent *stdinfo; // 定义目录项结构体
    // 遍历目录项
    while (1)
    {
        // 获取文件夹中的一个文件
        stdinfo = readdir(dir);
        if (stdinfo == nullptr)
        {
            break;
        }
        string name = stdinfo->d_name;   // 获取文件名
        if (name == "." || name == "..") // 如果是当前目录或上级目录，跳过
        {
            continue;
        }
        // 以 . 开头的隐藏文件（.gitkeep 等）不列进页面
        if (name.empty() || name[0] == '.')
        {
            continue;
        }
        // 目录不列入文件列表，否则断点暂存目录 filedir/.upload 会混进来，
        // 用户点它就是一个 404/越界，看着像 bug
        struct stat st;                                                            // 定义文件状态结构体
        if (stat((dirName + "/" + name).c_str(), &st) == 0 && S_ISDIR(st.st_mode)) // 如果是目录，跳过
        {
            continue;
        }
        resVec.push_back(name); // 将文件名加入结果向量
    }
    // 原实现从头到尾没关目录，每次刷新列表漏一个 fd，访问几百次就 EMFILE
    closedir(dir); // 关闭目录，释放资源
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
    if (contentLength != "") // 如果消息体长度不为空
    {
        headerOpt += "Content-Length: " + contentLength + "\r\n"; // 添加 Content-Length 头部，指定消息体长度
    }
    // 添加消息体类型字段
    if (contentType != "") // 如果消息体类型不为空
    {
        if (contentType == "html") // 如果是网页
        {
            headerOpt += "Content-Type: text/html;charset=UTF-8\r\n"; // 发送网页时指定的类型
        }
        else if (contentType == "file")
        {
            headerOpt += "Content-Type: application/octet-stream\r\n"; // 发送文件时指定的类型
        }
        else
        {
            // 传入的已经是完整 MIME 值（例如 "text/css; charset=UTF-8"），直接使用
            headerOpt += "Content-Type: " + contentType + "\r\n"; // 直接使用传入的 MIME 类型
        }
    }
    // 添加重定向位置字段
    if (redirectLocation != "")
    {
        headerOpt += "Location: " + redirectLocation + "\r\n";
    }
    // 添加文件范围的字段
    // 调用方传进来的就是完整的头值，形如 "bytes 0-99/1000"。
    // 早期这里拼的是 "Content-Range: 0-" + 末字节位置，缺 "bytes " 前缀和 "/总长"，
    // 是非法格式；正确的 206 响应头在下载分支里单独拼，这个参数只在确实需要时用。
    if (contentRange != "") // 如果内容范围不为空
    {
        headerOpt += "Content-Range: " + contentRange + "\r\n"; // 添加 Content-Range 头部，指定内容范围
    }
    headerOpt += "Connection: keep-alive\r\n"; // 添加连接保持活跃的头部
    return headerOpt;                          // 返回构建好的消息头字符串
}