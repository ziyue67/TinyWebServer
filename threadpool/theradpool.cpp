#include "theradpool.h"

ThreadPool::ThreadPool(int threadNum)
    : m_threadNum(threadNum)
{
    // 初始化互斥锁，用于保护事件队列
    int ret = pthread_mutex_init(&queueLocker, nullptr);
    if (ret != 0)
    {
        throw std::runtime_error("初始化互斥量失败");
    }
    // 初始化信号量，初始化0（表示队列中暂无事件）
    ret = sem_init(&queueEventNUm, 0, 0);
    if (ret != 0)
    {
        throw std::runtime_error("初始化信号量失败");
    }
    // 创建线程ID数组
    m_threads = new pthread_t[m_threadNum];
    for (int i = 0; i < m_threadNum; ++i)
    {
        // 创建工作线程，worker为静态入口函数
        ret = pthread_create(m_threads + i, nullptr, worker, this);
        if (ret != 0)
        {
            delete[] m_threads; // 创建失败时清理资源
            throw std::runtime_error("线程创建失败");
        }
        // 将线程设置为分离状态
        ret = pthread_detach(m_threads[i]);
        ++tnum;      // 全局线程计数增加
        usleep(100); // 短暂休眠确保线程有序启动（调试用途）
        if (ret != 0)
        {
            delete[] m_threads; // 设置失败时清理资源
            throw std::runtime_error("设置脱离线程失败");
        }
    }
}
// 析构函数：清理资源
ThreadPool::~ThreadPool()
{ // 销毁互斥锁
    pthread_mutex_destroy(&queueLocker);
    // 销毁信号量
    sem_destroy(&queueEventNUm);
    // 释放线程ID数组内存
    delete[] m_threads;
}
// 向事件队列添加待处理事件
int ThreadPool::appendEvent(EventBase *event, const string eventType)
{
    int ret = 0;
    // 加锁保护事件队列
    ret = pthread_mutex_lock(&queueLocker);
    if (ret != 0)
    {
        cout << outHead("error") << "事件队列加锁失败" << endl;
        return -1;
    }
    // 将事件添加到队列尾部（这里必须真正入队，否则信号量计数与队列长度不一致）
    m_workQueue.push(event);
    ret = pthread_mutex_unlock(&queueLocker);
    if (ret != 0)
    {
        cout << outHead("error") << "事件队列解锁失败" << endl;
        return -2;
    }
    // 增加信号量值
    ret = sem_post(&queueEventNUm);
    if (ret != 0)
    {
        cout << outHead("error") << "事件队列信号量 post 失败" << endl;
        return -3;
    }
    return 0; // 添加成功
}
// 静态工作线程入口函数
void *ThreadPool::worker(void *arg)
{
    // 将void *参数转换为ThreadPool实例指针
    ThreadPool *thisw = static_cast<ThreadPool *>(arg);
    // 调用实例的run方法进入事件处理循环
    thisw->run();
    return thisw;
}

void ThreadPool::run()
{
    int threadN = tnum; // 获取当前线程编号（用于日志）
    cout << outHead("info") << "线程 " << threadN << " 正在执行" << endl;
    // 无限循环处理事件
    while (1)
    {
        // 等待信号量
        int ret = sem_wait(&queueEventNUm);
        if (ret != 0)
        {
            cout << outHead("error") << "等待队列事件失败" << endl;
            return;
        }
        cout << outHead("log") << "线程 " << threadN << " 收到事件" << endl;

        // 加锁访问事件队列
        ret = pthread_mutex_lock(&queueLocker);
        if (ret != 0)
        {
            cout << outHead("error") << "ThreadPool:run() : 事件队列加锁失败" << endl;
            return;
        }

        // 从队列前端获取事件
        EventBase *curEvent = m_workQueue.front();
        m_workQueue.pop(); // 移除已获取的事件
        // 解锁事件队列
        ret = pthread_mutex_unlock(&queueLocker);
        if (ret != 0)
        {
            cout << outHead("error") << "ThreadPool:run() : 事件队列解锁失败" << endl;
            return;
        }
        // 空事件检查（安全防护）
        if (curEvent == nullptr)
        {
            continue;
        }
        // 处理事件
        cout << outHead("info") << "线程 " << threadN << " 开始处理事件" << endl;
        curEvent->process(); // 调用事件的处理方法
        cout << outHead("info") << "线程 " << threadN << " 处理事件完成" << endl;

        // 销毁已处理的事件对象
        delete curEvent;
    }
}
