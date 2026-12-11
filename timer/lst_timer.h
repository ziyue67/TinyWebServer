/* 功能：升序双向链表定时器
 *
 * 与原项目的事件驱动模型配合方式：
 * 主线程收到 SIGALRM 后通过管道把信号值送进 epoll（统一事件源），
 * epoll 检测到管道可读，主线程调用 tick() 处理所有到期节点。
 * 这样定时器逻辑全部在 IO 线程内完成，不需要额外线程，也不需要在信号处理
 * 函数里碰任何非异步信号安全的操作。
 *
 * 数据结构：带头尾哨兵的升序双向链表。插入 O(n)，但常规场景 n 很小；
 * 到期判断只看表头，所以 tick 是 O(k)，k 为到期节点数。
 */
#ifndef LST_TIMER_H
#define LST_TIMER_H

#include <time.h>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>
using namespace std;

class TimerList
{
public:
    // 超时回调，参数为连接的文件描述符
    using Callback = function<void(int)>;

    TimerList();
    ~TimerList();

    // 添加或刷新一个连接的定时器
    // fd         连接文件描述符
    // timeoutSec 相对当前的超时时间（秒）
    // cb         到期后的回调
    void add(int fd, int timeoutSec, Callback cb);
    // 只更新已有连接的到期时间；连接不存在时按新增处理
    bool adjust(int fd, int timeoutSec);
    // 移除某个连接的定时器（连接关闭时调用）
    void remove(int fd);
    // 处理所有到期节点，调用它的回调函数
    void tick();
    size_t size() const;
    // 停止后 tick 不再触发回调（用于服务器退出流程）
    void stop();

private:
    struct Node{
        int fd;
        time_t expire;
        Callback cb;
        Node *prev;
        Node *next;
    };
    TimerList(const TimerList &) = delete;
    TimerList &operator=(const TimerList &) = delete;

    // 按到期时间升序插入，调用前需持有 m_mutex
    void insertLocked(Node *node);
    // 从链表摘下并释放，调用前需持有 m_mutex
    void detachLocked(Node *node);

    Node m_head; // 头哨兵，m_head.next 是最早到期的节点
    Node m_tail; // 尾哨兵，插入时从尾部往前找位置
    // fd -> 节点，便于 O(1) 定位
    unordered_map<int, Node *> m_index; 
    mutable mutex m_mutex; // 保护链表和索引
    bool m_stopped; // 是否停止定时器
};

#endif