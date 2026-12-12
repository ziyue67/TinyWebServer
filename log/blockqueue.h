/* 功能：有界阻塞队列（日志模块的生产者-消费者缓冲区）
 *
 * 设计取舍：
 * 1：容量固定、环形数组，避免日志量大时反复分配内存；
 * 2：提供 push（满则等待）与 tryPush（满则丢弃）两种入队方式。
 *    服务器日志走 tryPush —— 日志阻塞主业务流程比丢日志更危险；
 * 3：close() 会唤醒所有等待者，析构时一定先 close 再回收，防止工作线程悬挂。
 */

#ifndef BLOCKQUEUE_H
#define BLOCKQUEUE_H

#include <vector>
#include <mutex>
#include <condition_variable>
#include <cstddef>

template <typename T>
class BlockQueue
{
public:
    explicit BlockQueue(size_t capacity = 4096)
        : m_items(capacity), m_capacity(capacity ? capacity : 1),
          m_head(0), m_tail(0), m_size(0), m_closed(false) {}

    ~BlockQueue() { close(); }

    // 队列满时阻塞等待，被 close 唤醒后返回 false
    bool push(const T &item)
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        while (!m_closed && m_size == m_capacity)
        {
            m_notFull.wait(lk);
        }
        if (m_closed)
        {
            return false;
        }
        m_items[m_tail] = item;
        m_tail = (m_tail + 1) % m_capacity;
        ++m_size;
        m_notEmpty.notify_one();
        return true;
    }

    // 队列满时立即返回 false（调用方自行决定丢弃策略）
    bool tryPush(const T &item)
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        if (m_closed || m_size == m_capacity)
        {
            return false;
        }
        m_items[m_tail] = item;
        m_tail = (m_tail + 1) % m_capacity;
        ++m_size;
        m_notEmpty.notify_one();
        return true;
    }

    // 队列空时阻塞等待；被 close 唤醒且确实为空时返回 false
    bool pop(T &item)
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        while (!m_closed && m_size == 0)
        {
            m_notEmpty.wait(lk);
        }
        if (m_size == 0)
        {
            return false;
        }
        item = m_items[m_head];
        m_head = (m_head + 1) % m_capacity;
        --m_size;
        m_notFull.notify_one();
        return true;
    }

    bool empty()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        return m_size == 0;
    }

    bool full()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        return m_size == m_capacity;
    }

    size_t size()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        return m_size;
    }

    // 关闭队列：唤醒所有等待线程，之后 push 一律失败
    void close()
    {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_closed = true;
        }
        m_notEmpty.notify_all();
        m_notFull.notify_all();
    }

    void clear()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_head = 0;
        m_tail = 0;
        m_size = 0;
    }

private:
    std::vector<T> m_items; // 环形缓冲区
    size_t m_capacity;      // 容量
    size_t m_head;          // 队头下标
    size_t m_tail;          // 队尾下标
    size_t m_size;          // 当前元素个数

    std::mutex m_mutex;
    std::condition_variable m_notEmpty;
    std::condition_variable m_notFull;
    bool m_closed;
};

#endif // BLOCKQUEUE_H
