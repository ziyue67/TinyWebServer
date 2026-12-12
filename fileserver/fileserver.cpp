#include "fileserver.h" // 包含自定义头文件
#include <cerrno>
#include <csignal>
#include <cstring> // memset：替代已废弃的 POSIX bzero
#include <iostream>
#include <stdexcept>
#include "../db/user_auth.h"          // UserAuth::instance()
#include "../upload/upload_session.h" // UploadManager::instance()
// 静态成员初始化
int WebServer::m_epollfd = -1;
bool WebServer::isStop = false;
int WebServer::eventHandlerPipe[2] = {-1, -1};

WebServer::WebServer()
{
    // 初始化成员变量
    m_listenfd = -1;
    threadPool = nullptr;
    timerList = nullptr; // 新增
}
WebServer::~WebServer()
{

    // 新增：先把还在登记的连接全关掉。必须在关 epoll 之前，
    // 因为 closeAll 内部要用 epollFd 把 fd 从监听里摘下来
    closeAllConnections();
    // 新增：释放定时器
    if (timerList != nullptr)
    {
        delete timerList;
    }
    // 关闭监听套接字
    if (m_listenfd != -1)
    {
        close(m_listenfd);
    }
    // 关闭epoll实例
    if (m_epollfd != -1)
    {
        close(m_epollfd);
    }
    // 关闭事件处理管道
    if (eventHandlerPipe[0] != -1)
    {
        close(eventHandlerPipe[0]);
    }
    if (eventHandlerPipe[1] != -1)
    {
        close(eventHandlerPipe[1]);
    }
    // 释放线程池资源
    if (threadPool != nullptr)
    {
        delete threadPool;
    }
}
// 创建监听套接字
int WebServer::createListenFd(int port, const char *ip)
{
    // 清空并初始化服务器地址
    // 注意：bzero 从 POSIX.1-2008 起已废弃，且声明在 <strings.h>，严格模式下不可见
    // memset 与之语义完全等价，且为标准 C/C++ 接口
    memset(&m_serverAddr, 0, sizeof(m_serverAddr));
    m_serverAddr.sin_family = AF_INET;   // IPv4协议
    m_serverAddr.sin_port = htons(port); // 设置端口号（主机字节序转换网络字节序）
    // 根据传进来的IP确定绑定地址

    if (ip != nullptr)
    {
        // 绑定指定IP
        m_serverAddr.sin_addr.s_addr = inet_addr(ip);
    }
    else
    {
        // 绑定任意可用的地址
        m_serverAddr.sin_addr.s_addr = htonl(INADDR_ANY);
    }
    // 创建TCP套接字
    m_listenfd = socket(PF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listenfd < 0)
    {
        cout << outHead("error") << "套接字创建失败" << endl;
        return -1;
    }
    // 保存函数执行的返回结果
    int ret = 0;
    int reuseAddr = 1;
    // 设置地址重用选项（防止TIME_WAIT状态导致绑定失败）
    ret = setsockopt(m_listenfd, SOL_SOCKET, SO_REUSEADDR, &reuseAddr, sizeof(reuseAddr));
    if (ret != 0)
    {
        cout << outHead("error") << "套接字设置地址重用失败" << endl;
        return -2;
    }

    // 绑定套接字到指定地址
    ret = bind(m_listenfd, (sockaddr *)&m_serverAddr, sizeof(m_serverAddr));
    if (ret != 0)
    {
        cout << outHead("error") << "套接字绑定地址失败" << endl;
        return -3;
    }
    // 开始监听（设置等待连接队列最大长度为：5）
    // 监听套接字，backlog 用 SOMAXCONN（原来写 5，高并发时内核会直接丢弃排队连接）
    ret = listen(m_listenfd, SOMAXCONN);
    if (ret != 0)
    {
        cout << outHead("error") << "套接字开启监听失败" << endl;
        return -4;
    }

    return 0;
}
// 创建epoll实例
int WebServer::createEpoll()
{
    // 创建epoll实例
    // 注意：epoll_create1 的参数是 flags（只能是 0 或 EPOLL_CLOEXEC），不是容量
    // 需要指定容量的老接口是 epoll_create(int size)，新代码一律用 epoll_create1(0)
    m_epollfd = epoll_create1(EPOLL_CLOEXEC);
    if (m_epollfd < 0)
    {
        cout << outHead("error") << "创建epoll失败" << endl;
        return -1;
    }
    bindEpollFd(m_epollfd); // 新增：把 epoll fd 交给事件层，定时器回调要用
    return 0;
}
// 将监听套接字添加到epoll监控
int WebServer::epollAddListenFd()
{
    // 设置监听套接字为非阻塞模式
    setNonBlocking(m_listenfd);
    // 将监听套接字添加到epoll监控（边缘触发模式）
    int ret = addWaitFd(m_epollfd, m_listenfd, true, false);
    if (ret != 0)
    {
        cout << outHead("error") << "添加监控Listen套接字失败" << endl;
        return -1;
    }
    cout << outHead("info") << "epoll中添加监听套接字成功" << endl;
    return 0;
}
// 添加事件处理管道到epoll监控
int WebServer::epollAddEventPipe()
{
    // 创建全双工管道（统一事件源）
    int ret = socketpair(PF_UNIX, SOCK_STREAM, IPPROTO_TCP, eventHandlerPipe);
    if (ret != 0)
    {
        cout << outHead("error") << "创建双向管道失败" << endl;
        return -1;
    }
    // 设置管道两端为非阻塞模式
    ret = setNonBlocking(eventHandlerPipe[0]); // 读端
    if (ret != 0)
    {
        cout << outHead("error") << "设置pipe[0]非阻塞失败" << endl;
        return -2;
    }
    ret = setNonBlocking(eventHandlerPipe[1]); // 读端
    if (ret != 0)
    {
        cout << outHead("error") << "设置pipe[1]非阻塞失败" << endl;
        return -3;
    }
    // 将管道读端添加到epoll监控（水平触发模式）
    ret = addWaitFd(m_epollfd, eventHandlerPipe[0]);
    if (ret != 0)
    {
        cout << outHead("error") << "添加监控pipe[0]失败" << endl;
        return -4;
    }
    return 0;
}
// 设置信号处理
int WebServer::addHandleSig(int signo)
{
    int ret = 0;
    // 默认处理SIGINT（终端中断）、SIGTERM（终止）和SIGALRM（定时器）信号
    if (signo == -1)
    {
        struct sigaction act;
        act.sa_handler = setSigHandler; // 设置统一信号处理函数
        sigfillset(&act.sa_mask);       // 阻塞所有其他信号
        act.sa_flags = 0;               // 无特殊标志
        // 注册SIGINT信号处理
        ret = sigaction(SIGINT, &act, nullptr);
        if (ret != 0)
        {
            cout << outHead("error") << "SIGINT指定信号处理函数失败" << endl;
            return -1;
        }
        ret = sigaction(SIGTERM, &act, nullptr);
        if (ret != 0)
        {
            cout << outHead("error") << "SIGTERM指定信号处理函数失败" << endl;
            return -1;
        }
        ret = sigaction(SIGALRM, &act, nullptr);
        if (ret != 0)
        {
            cout << outHead("error") << "SIGALRM指定信号处理函数失败" << endl;
            return -1;
        }
        return 0;
    }
    // 处理指定信号
    struct sigaction act;
    act.sa_handler = setSigHandler;
    sigfillset(&act.sa_mask);
    act.sa_flags = 0;
    ret = sigaction(signo, &act, nullptr);
    if (ret != 0)
    {
        cout << outHead("error") << "指定信号处理函数失败" << endl;
        return -1;
    }

    return 0;
}
// 静态信号处理函数
void WebServer::setSigHandler(int signo)
{
    // 处理终止信号
    if ((signo == SIGINT) || (signo == SIGTERM))
    {
        isStop = true; // 设置服务器停止标志
        return;
    }
    // 保存并恢复errno
    int saveErrno = errno;
    // 通过管道发送信号值
    char msg = signo;
    int ret = send(eventHandlerPipe[1], &msg, 1, 0);
    if (ret < 0)
    {
        cout << outHead("error") << "信号处理失败" << endl;
    }
    errno = saveErrno; // 恢复原始errno
}
// 主事件循环--等待并处理epoll事件
int WebServer::waitEpoll()
{
    isStop = false;             // 确保服务器运行标志为false
    EventBase *event = nullptr; // 事件基类指针

    // 主事件循环
    while (!isStop)
    {
        // 等待epoll事件
        int resNum = epoll_wait(m_epollfd, resEvents, MAX_RESEVENT_SIZE, -1);
        // 处理epoll_wait错误
        if (resNum < 0 & errno != EINTR)
        {
            cout << outHead("error") << "epoll_wait执行错误" << endl;
            return -1;
        }
        string eventType; // 事件类型描述

        // 处理所有就绪事件
        for (int i = 0; i < resNum; ++i)
        {
            int resfd = resEvents[i].data.fd;
            // 1：监听套接字事件（新连接）
            if (resfd == m_listenfd)
            {
                cout << outHead("info") << "有新的连接请求" << endl;
                event = new AcceptConn(m_listenfd, m_epollfd); // 创建接受连接事件
                eventType = "新连接事件";
            } // 2：管道事件（信号触发）
            else if ((resfd == eventHandlerPipe[0]) && (resEvents[i].events & EPOLLIN))
            {
                // 管道可读
                eventType = "新信号事件";
            } // 3：可读事件（客户端数据不确定）
            else if (resEvents[i].events & EPOLLIN)
            {
                event = new HandleRecv(resEvents[i].data.fd, m_epollfd); // 创建读事件
                eventType = "新可读事件";
            } // 4：可写事件（套接字可发送数据）
            else if (resEvents[i].events & EPOLLOUT)
            {
                event = new HandleSend(resEvents[i].data.fd, m_epollfd); // 创建写事件
                eventType = "新可写事件";
            }
            // 将有效事件加入线程池队列
            if (event != nullptr)
            {
                threadPool->appendEvent(event, eventType); // 由线程池异步处理
                event = nullptr;                           // 重置指针
            }
        }
    }

    return 0;
}

// 创建线程池
int WebServer::createThreadPool(int threadNum)
{
    try
    {
        threadPool = new ThreadPool(threadNum); // 创建指定大小的线程池
    }
    catch (runtime_error &err)
    {
        cout << err.what() << endl; // 捕获并输出异常
    }
    if (threadPool == nullptr)
    {
        cout << outHead("error") << "线程池创建失败" << endl;
        return -1;
    }
    return 0;
}
// 初始化定时器、用户库、上传目录
int WebServer::initModules(int idleTimeoutSec){
    timerList = new TimerList(); // 创建定时器列表
    bindTimerList(timerList, idleTimeoutSec); // 绑定定时器列表和超时时间
    cout << outHead("info") << "空闲连接超时设置为 " << idleTimeoutSec << " 秒" << endl;
    // 初始化用户认证模块
    UserAuth::instance().init("db/users.db");
    UploadManager::instance().init("filedir/.upload");
    // 启动时清一遍上次异常退出留下的半截分片
    UploadManager::instance().cleanupStale(24 * 3600); // 清理超过24小时未更新的未完成上传
    return 0;
}
// 关闭所有仍在登记的连接
void WebServer::closeAllConnections()
{
    EventBase::closeAll(m_epollfd);
}
