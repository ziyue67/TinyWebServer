#ifndef UTILS_H
#define UTILS_H

#include <chrono>
#include <ctime>
#include <iostream>
#include <string>
#include <time.h>
#include <sys/time.h>  // gettimeofday / struct timeval（Linux 下不在 <time.h> 里）
#include <sys/epoll.h> // epoll相关函数和数据结构
#include <fcntl.h>     // 文件控制相关函数
#include <time.h>      // 获取时间相关函数
using namespace std;

// 生成格式化的日志头部信息
string outHead(const string logType);
// 向epoll实例中添加要监控的文件描述符
int addWaitFd(int epollFd, int newFd, bool edgeTrigger = false, bool isOneshot = false);

// 修改epoll中已经监控的文件描述符的事件
int modifyWaitFd(int epollFd, int modFd, bool edgeTrigger = false, bool restOneshot = false, bool addEpollout = false);

// 从epoll实例中删除监控的文件描述符
int deleteWaitFd(int epllFd, int deleteFd);

// 设文件描述符为非阻塞模式
int setNonBlocking(int fd);
#endif