#include "fileserver.h" // 包含自定义头文件
#include <cerrno>
#include <csignal>
#include <iostream>
#include <stdexcept>

// 静态成员初始化
int WebServer::m_epollfd = -1;
bool WebServer::isStop = false;
int WebServer::eventHandlerPipe[2] = {-1, -1};

WebServer::WebServer()
{
    // 初始化成员变量
    m_listenfd = -1;
    threadPool = nullptr;
}
WebServer::~WebServer()
{
    // 关闭监听套接字
    if (m_listenfd !=-1){
        close(m_listenfd);
    }
    // 关闭epoll实例
    if(m_epollfd !=-1){
        close(m_epollfd);
    }
    // 关闭事件处理管道
    if(eventHandlerPipe[0]!=-1){
        close(eventHandlerPipe[0]);
    }
    if(eventHandlerPipe[1]!=-1){
        close(eventHandlerPipe[1]);
    }
    // 释放线程池资源
    if(threadPool !=nullptr){
        delete threadPool;
    }
}
// 创建监听套接字
int WebServer::createListenFd(int port, const char *ip)
{
    return 0;
}
// 创建epoll实例
int WebServer::creatEpoll()
{
    // 创建epoll实例
    m_epollfd = epoll_create1(100);
    if(m_epollfd <0){
        cout << outHead("error") << "创建epoll失败" << endl;
        return -1;
    }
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
    return 0;
}
// 设置信号处理
int WebServer::addHandleSig(int signo)
{
    return 0;
}
// 静态信号处理函数
void WebServer::setSigHandler(int signo)
{
}
// 主事件循环--等待并处理epoll事件
int WebServer::waitEpoll()
{
    return 0;
}

// 主事件循环--等待并处理epoll事件
int WebServer::waitEpoll(){

}
// 创建线程池
int WebServer::createThreadPoll(int threadNum)
{
    return 0;
}