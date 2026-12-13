/* 功能：HTTP服务器事件处理类的定义，处理各种网络事件的核心类 */

#ifndef MYEVENT_H
#define MYEVENT_H

#include <dirent.h>
#include <fstream>
#include <vector>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <sys/stat.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <sys/sendfile.h>
#include <unistd.h>

#include "../message/message.h"
#include "../utils/utils.h"
#include "../timer/lst_timer.h"
using namespace std;

// 线程安全的状态表：fd -> 状态对象
//
// 为什么要包一层：std::unordered_map 的 operator[] 在键不存在时会插入，
// 插入可能触发 rehash（改写桶数组和桶内链表指针）。线程池里多个工作线程
// 同时处理不同连接时，会并发对同一张表做 operator[]，一旦两个线程同时
// rehash，另一个线程正在遍历的桶指针就被写坏 —— 表现为偶发 SIGSEGV，
// 崩溃点落在 unordered_map 内部的 _M_find_before_node / _M_key_equals。
// （并发 12 连接压测 30MB 文件可稳定复现。）
//
// 做法：把"插入/删除/遍历"这些会改结构的操作放进内部互斥量串行化。
// 已经取到的 T& 不需要再保护 —— unordered_map 是节点式容器，rehash 只
// 影响桶数组，不会让已有元素的引用失效（C++11 起有明确保证）。
//
// 因此原来 189 处 requestStatus[fd] / responseStatus[fd] 的写法全部保持不变。
template <typename T>
class FdStatusMap
{
public:
    // 取（必要时创建）某个 fd 的状态对象
    T &operator[](int fd)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        return m_map[fd]; // operator[] 在键不存在时会插入一个默认构造的 T 对象
    }

    // 删除某个 fd 的状态对象
    void erase(int fd)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_map.erase(fd);
    }

    // 判断某个 fd 是否已有状态对象
    bool contains(int fd) const
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        return m_map.find(fd) != m_map.end(); // 查找不到返回 end()，否则返回迭代器
    }

    // 拍一份 fd 快照，供遍历使用（不要在持锁时回调别的加锁逻辑）
    vector<int> fdList() const
    {
        std::lock_guard<std::mutex> lk(m_mtx); // 保护 m_map 遍历
        vector<int> res; // 预分配空间，避免多次扩容
        res.reserve(m_map.size()); // 预分配空间，避免多次扩容
        for (typename std::unordered_map<int, T>::const_iterator it = m_map.begin();
             it != m_map.end(); ++it) // 遍历哈希表
        {
            res.push_back(it->first); // 保存 fd
        }
        return res; // 返回 fd 快照
    }

private:
    unordered_map<int, T> m_map; // fd -> 状态对象
    mutable std::mutex m_mtx;       // 保护 m_map 的互斥量，mutable 允许 const 成员函数也能加锁
};

// 定义基类：事件处理基类
// 提供所有事件处理类的公共接口和共享数据
class EventBase
{
public:
    EventBase() {}
    virtual ~EventBase() {}

protected:
    // 请求状态映射表，键(文件描述符)，值（对应的Request对象）
    // 静态成员，所有事件处理类共享，用于跟踪每个连接的请求处理状态
    // 自带互斥量，多线程并发读写安全（见 FdStatusMap 上方说明）
    static FdStatusMap<Request> requestStatus;

    // 响应状态映射表。键（文件描述符），值（对应的Response对象）
    // 静态成员，所有事件处理类共享，用于跟踪每个连接的响应处理状态
    static FdStatusMap<Response> responseStatus;

    // 两张表的结构操作已经由 FdStatusMap 内部互斥量保护，
    // 原来那个文件级 g_statusMutex 已删除，避免两把锁管一件事。

public:
    // 事件处理接口
    // 纯虚函数，派生类必须实现具体的处理逻辑
    virtual void process() = 0;

    // 统一关闭连接：清理两张状态表、从 epoll 摘除、关闭套接字（含 TLS 会话）
    // 供超时清理与出错分支共用，避免漏掉某一步导致 fd 泄漏
    static void closeConnection(int epollFd, int fd);

    // 关闭所有仍在登记的连接（进程退出前调用）
    static void closeAll(int epollFd);
};

// 定义：处理新连接事件
// 接受新连接事件处理类
// 处理服务器监听套接字上的新连接事件
class AcceptConn : public EventBase
{
public:
    // 构造函数
    AcceptConn(int listenFd, int epollFd) : m_listenFd(listenFd), m_epollFd(epollFd) {}
    virtual ~AcceptConn() {}

    // 处理新连接事件
    // 1.接受新连接 2.设置连接为非阻塞模式 3.将新连接添加到epoll监听
    virtual void process() override;

private:
    int m_listenFd;          // 监听套接字文件描述符
    int m_epollFd;           // epoll实例文件描述符
    int accetpFd;            // 接受的连接文件描述符
    sockaddr_in clientAddr;  // 客户端地址信息
    socklen_t clientAddrLen; // 客户端地址结构体长度
};

// 定义：处理信号事件
// 信号事件处理类
// 主线程收到信号后把信号值写进管道，这里从管道读出来做实际处理，
// 这就是"统一事件源"的落地：信号也变成 epoll 上的一次可读事件
class HandleSig : public EventBase
{
public:
    HandleSig(int epollFd, int pipeReadFd, TimerList *timerList)
        : m_epollFd(epollFd), m_pipeReadFd(pipeReadFd), m_timerList(timerList) {}
    virtual ~HandleSig() {}

    // 读取管道中的信号值；SIGALRM 触发定时器到期检查
    virtual void process() override;

private:
    int m_epollFd;          // epoll 实例，关闭超时连接时要用
    int m_pipeReadFd;       // 统一事件源管道的读端
    TimerList *m_timerList; // 定时器链表
};

// 定义：处理接收数据事件
// 接收数据事件处理类
// 处理客户端套接字上的可读事件
class HandleRecv : public EventBase
{
public:
    HandleRecv(int clientFd, int epollFd)
        : m_clientFd(clientFd), m_epollFd(epollFd) {}
    virtual ~HandleRecv() {}

    // 处理接收数据事件
    // 1.接收客户端数据 2.解析HTTP请求 3.根据请求类型构建响应
    virtual void process() override;

private:
    int m_clientFd; // 客户端套接字文件描述符
    int m_epollFd;  // epoll实例文件描述符
};

// 定义：处理发送数据事件
// 发送数据事件处理类
// 处理客户端套接字上的可写事件
class HandleSend : public EventBase
{
public:
    HandleSend(int clientFd, int epollFd) : m_clientFd(clientFd), m_epollFd(epollFd) {}
    virtual ~HandleSend() {}

    // 处理发送数据事件
    // 构建HTTP响应 2.发送响应数据 3.处理发送失败情况
    virtual void process() override;

    // 构建HTTP状态行
    // 参数：HTTP协议版本；状态码；状态描述
    string getStatusLine(const string &httpVersion,
                              const string &statusCode,
                              const string &statusDes);

    // 构建文件列表HTML页面
    // 参数：输出参数，存储生成的HTML
    void getFileLIstPage(string &fileListHtml);

    // 获取目录中的文件列表
    // 参数：目录路径；输出参数，存储文件列表
    /**
     *@brief 获取目录中的文件列表
     *@param dirName 目录路径
     *@param resVec 输出参数，存储文件列表
     */
    void getFileVec(const string dirName, vector<string> &resVec);

    /**
     * @brief 构造HTTP消息头
     * @param contentLength 消息体长度
     * @param contentType 消息体类型
     * @param redirectLocation 重写向位置（可选）
     * @param contentRange 完整的 Content-Range 头值，如 "bytes 0-99/1000"（可选）
     * @param 格式化之后的消息头字符串
     */
    string getMessHeader(const string contentLength,
                              const string contentType,
                              const string redirectLoction = "",
                              const string contentRange = "");

private:
    int m_clientFd; // 客户端套接字文件描述符
    int m_epollFd;  // epoll实例文件描述符
};

// 由 WebServer 在启动时注入全局定时器，供各事件处理类刷新连接超时
// timeoutSec 为该连接的默认空闲超时（秒），来自配置文件
void bindTimerList(TimerList *timerList, int timeoutSec);

// 注入 epoll 实例描述符，供定时器回调关闭连接时摘除监控
void bindEpollFd(int epollFd);

// 刷新指定连接的空闲超时；定时器未注入时安全地什么都不做
void touchConnTimer(int fd);

#endif // !MYEVENT_H
