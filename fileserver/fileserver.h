#ifndef WEBSERVER_H
#define WEBSERVER_H

#include <signal.h>                   // 信号处理相关函数
#include <sys/types.h>                // 基本系统数据类型
#include <stdexcept>                  // 标准异常类
#include <errno.h>                    // 错误号定义
#include "../threadpool/threadpool.h" // 自定义线程池
#include <netinet/in.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <cerrno>
#include "../timer/lst_timer.h"
#define MAX_RESEVENT_SIZE 1024 // epoll_wait单次返回的最大事件数

class WebServer
{
public:
    WebServer();  // 构造函数
    ~WebServer(); // 析构函数
    // 创建监听套接字
    int createListenFd(int port, const char *ip = nullptr);
    // 创建epoll实例
    int createEpoll();
    // 将监听套接字添加到epoll监控
    int epollAddListenFd();
    // 添加事件处理管道到epoll监控
    int epollAddEventPipe();
    // 设置信号处理
    int addHandleSig(int signo = -1);
    // 静态信号处理函数
    static void setSigHandler(int signo);
    // 主事件循环--等待并处理epoll事件
    int waitEpoll();
    // 创建线程池
    int createThreadPool(int threadNum = 8);
    int initModules(int idleTimeoutSec);
    // 关闭所有仍在登记的连接（退出前调用）
    void closeAllConnections();
    TimerList *timerList;

private:
    int m_listenfd;            // 监听套接字描述符
    sockaddr_in m_serverAddr; // 服务器地址
    static int m_epollfd;      // epoll文件描述符（静态共享）
    static bool isStop;        // 服务器停止标志（静态共享）
    static int eventHandlerPipe[2]; // 事件处理管理（统一事件源）：[0]读端 [1]写端
    epoll_event resEvents[MAX_RESEVENT_SIZE]; // epoll_wait返回的就绪事件数组
    ThreadPool *threadPool;                   // 线程池指针
};

#endif
