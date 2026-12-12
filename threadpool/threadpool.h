/**
 * 1:用于创建线程池
 * 2:每个线程中等待事件队列中添加新事件（EventBase 指针指向的派生类）
 * 3:有新事件时，分配给一个线程处理，线程中调用事件中process()方法处理该事件
 */
#ifndef THREADPOOL_H
#define THREADPOOL_H

#include <queue>
#include <stdexcept>   // 标准异常处理
#include <pthread.h>   // POSIX线程库
#include <semaphore.h> // 信号量操作
#include <mutex>
#include <memory>
#include "../event/myevent.h" // 自定义事件基类

static int tnum = 0;
class ThreadPool
{
public:
    ThreadPool(int threadNum);
    ~ThreadPool();
    // 向事件队列添加待处理事件
    int appendEvent(EventBase *event, const std::string eventType);

private:
    // 静态工作线程入口函数
    static void *worker(void *arg);
    // 线程主循环：等待并处理事件
    void run();
    // 线程数量
    int m_threadNum;
    // 线程ID
    pthread_t *m_threads;
    // 事件队列
    queue<EventBase *> m_workQueue;
    // 队列互斥锁
    pthread_mutex_t queueLocker;
    // 事件信号量
    sem_t queueEventNUm;
};
#endif