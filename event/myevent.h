/* 功能：HTTP服务器事件处理类的定义，处理各种网络事件的核心类 */
#ifndef MYEVENT_H
#define MYEVENT_H
#include <dirent.h>
#include <fstream>
#include <vector>
#include <cstdio>
#include <sys/stat.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <sys/sendfile.h>
#include <unistd.h>

#include "../message/message.h"
#include "../utils/utils.h"
#include "../timer/lst_timer.h"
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
    static unordered_map<int, Request> requestStatus;
    // 响应状态映射表。键（文件描述符），值（对应的Response对象）
    // 静态成员，所有事件处理类共享，用于跟踪每个连接的响应处理状态
    static unordered_map<int, Response> responseStatus;

public:
    // 事件处理接口
    // 纯虚函数，派生类必须实现具体的处理逻辑
    virtual void process() = 0;
    // 统一关闭连接：摘定时器、清状态表、摘 epoll、关套接字
    static void closeConnection(int epollFd, int fd);
    // 关闭所有仍在登记的连接（退出前调用）
    static void closeAll(int epollFd);
};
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
// 定义：处理信号事件（预留）
// 信号事件处理类
class HandleSig : public EventBase
{
public:
    HandleSig(int epollFd, int pipeReadFd, TimerList *timerList)
        : m_epollFd(epollFd), m_pipeReadFd(pipeReadFd), m_timerList(timerList) {}
    virtual ~HandleSig() {}

    // 从管道读出信号值；SIGALRM 触发定时器到期检查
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
    HandleRecv(int clientFd, int epollFd) : m_clientFd(clientFd), m_epollFd(epollFd) {}

    virtual ~HandleRecv() {}
    // 处理接收数据事件
    // 1.接收客户端数据 2.解析HTTP请求 3.根据请求类型构建响应
    virtual void process() override;

private:
    int m_clientFd; // 客户端套接字文件描述符
    int m_epollFd;  // epoll实例文件描述符
};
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
     * @brief 获取目录中的文件列表
     * @param dirNamde 目录路径
     * @param resVec 输出参数，存储文件列表
     */
    void getFileVec(const string dirName, vector<string> &resVec);
    /**
     *@brief 构造HTTP消息头
     @param contentLenght 消息体长度
     @param contentType 消息体类型
     @param redirectLocation 重写向位置（可选）
     @param contentRange 内容范围（可选）
     @param 格式化之后的消息头字符串
     */
    string getMessHeader(const string contentLenght,
                         const string contentType,
                         const string redirectLocation = "",
                         const string contentRange = "");

private:
    int m_clientFd; // 客户端套接字文件描述符
    int m_epollFd;  // epoll实例文件描述符
};

// 由 WebServer 启动时注入全局定时器与 epoll 句柄
void bindTimerList(TimerList *timerList, int timeoutSec);
void bindEpollFd(int epollFd);
// 刷新指定连接的空闲超时
void touchConnTimer(int fd);
#endif