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

#include <vector>             // 向量
#include <mutex>              // 互斥锁
#include <condition_variable> // 条件变量
#include <cstddef>            // size_t
using namespace std;

template <typename T>
class BlockQueue
{
public:
    explicit BlockQueue(size_t capacity = 4096)
        : m_items(capacity), m_capacity(capacity ? capacity : 1),
          m_head(0), m_tail(0), m_size(0), m_close(false) {}
    ~BlockQueue() { close(); }

    // 队列满时阻塞等待，被 close 唤醒后返回 false
    bool push(const T &iteam){
        unique_lock<std::mutex> lk(m_mutex);  // 加锁
        while(!m_closed &&m_size ==m_capacity){   // 队列满时阻塞等待
            m_notFull.wait(lk); 
        }
        if(m_closed) return false;  // 队列已关闭，返回 false
        m_items[m_tail] = iteam;  // 入队
        m_tail=(m_tail +1) % m_capacity;  // 队尾下标循环
        ++m_size;  // 元素个数加 1
        m_notEmpty.notify_one();  // 唤醒一个等待的消费者线程
        return true;  // 入队成功
    }
    // 队列满时立即返回 false（调用方自行决定丢弃策略）
    bool tryPush(const T &iteam){
        std::unique_lock<std::mutex> lk(m_mutex);  // 加锁
        if(m_closed ||m_size ==m_capacity)return false;  // 队列已关闭或满，返回 false
        m_items[m_tail] = iteam;                         // 入队
        m_tail = (m_tail + 1) % m_capacity;              // 队尾下标循环
        ++m_size;                                        // 元素个数加 1
        m_notEmpty.notify_one();                         // 唤醒一个等待的消费者线程
        return true;                                     // 入队成功
    }
    // 队列空时阻塞等待；被 close 唤醒且确实为空时返回 false
    bool pop(T &iteam){
        std::unique_lock<std::mutex> lk(m_mutex); // 加锁
        while(!m_closed &&m_size ==0){  // 队列空时阻塞等待
            m_notEmpty.wait(lk);   // 等待队列非空条件变量
        }
        if(m_size ==0)return false;  // 队列为空，返回 false
        iteam = m_items[m_head];  // 出队
        m_head =(m_head +1) % m_capacity;  // 队头下标循环
        --m_size;  // 元素个数减 1
        m_notFull.notify_one();  // 唤醒一个等待的生产者线程
        return true;  // 出队成功
    }
    bool empty()const{  // 队列空返回 true
        std::lock_guard<std::mutex> lk(m_mutex); // 加锁
        return m_size ==0;  // 队列为空返回 true
    }
    bool full()const{   // 队列满返回 true
        std::lock_guard<std::mutex> lk(m_mutex); // 加锁
        return m_size ==m_capacity;  // 队列满返回 true
    }
    size_t size(){
        std::lock_guard<std::mutex> lk(m_mutex); // 加锁
        return m_size;  // 返回当前元素个数
    }
    // 关闭队列：唤醒所有等待线程，之后 push 一律失败
    void close(){
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_closed = true;  // 设置关闭标志
        }// 释放锁
        m_notEmpty.notify_all();  // 唤醒所有等待的消费者线程
        m_notFull.notify_all();   // 唤醒所有等待的生产者线程
    }
    void clear(){
        std::lock_guard<std::mutex> lk(m_mutex); // 加锁
        m_head = 0;  // 队头下标重置
        m_tail = 0;  // 队尾下标重置
        m_size = 0;  // 元素个数重置
    }

    private : vector<T>
                  m_items; // 环形缓冲区
    size_t m_capacity; // 容量
    size_t m_head;     // 队头下标
    size_t m_tail;     // 队尾下标
    size_t m_size;     // 当前元素个数

    std::mutex mutex;                   // 互斥锁
    std::condition_variable m_notEmpty; // 队列非空条件变量
    std::condition_variable m_notFull;  // 队列非满条件变量
    bool m_closed;
};

#endif