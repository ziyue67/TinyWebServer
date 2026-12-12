#include "lst_timer.h"

TimerList::TimerList() : m_stopped(false)
{
    // 初始化两个哨兵，串成一个空链表
    m_head.fd = -1;
    m_head.expire = 0;
    m_head.prev = nullptr;
    m_head.next = &m_tail;

    m_tail.fd = -1;
    m_tail.expire = 0;
    m_tail.prev = &m_head;
    m_tail.next = nullptr;
}

TimerList::~TimerList()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Node *cur = m_head.next;
    while (cur != &m_tail)
    {
        Node *next = cur->next;
        delete cur;
        cur = next;
    }
    m_index.clear();
}
// 按到期时间升序插入，调用前需持有 m_mutex
void TimerList::insertLocked(Node *node)
{
    // 新节点的超时通常最长，从尾部往前找比从头部往后找更快命中
    Node *pos = m_tail.prev;
    while (pos != &m_head && pos->expire > node->expire)
    {
        pos = pos->prev;
    }
    // pos 是第一个比 node 早到期的节点，插入在它
    node->prev = pos;
    node->next = pos->next;
    pos->next->prev = node;
    pos->next = node;
}

// 只把节点从链表上摘下来，不释放内存、不动 m_index：
// 调用方还要接着用这个 node（adjust 要改 expire 再插回去），
// 所以 erase 和 delete 由调用方自己负责，否则 adjust 会 use-after-free
void TimerList::detachLocked(Node *node)
{
    node->prev->next = node->next;
    node->next->prev = node->prev;
    node->prev = nullptr;
    node->next = nullptr;
}

void TimerList::add(int fd, int timeoutSec, Callback cb)
{
    if (fd < 0)
    {
        return;
    }
    if (timeoutSec <= 0)
    {
        timeoutSec = 1;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    // 已有同 fd 节点：先摘掉旧的，保证一个连接只有一个定时器
    auto it = m_index.find(fd);
    if (it != m_index.end())
    {
        detachLocked(it->second);
        delete it->second;
        m_index.erase(it);
    }

    Node *node = new Node;
    node->fd = fd;
    node->expire = time(nullptr) + timeoutSec;
    node->cb = std::move(cb);
    node->prev = nullptr;
    node->next = nullptr;
    insertLocked(node);
    m_index[fd] = node;
}
bool TimerList::adjust(int fd, int timeoutSec)
{
    if (fd < 0)
    {
        return false;
    }
    if (timeoutSec <= 0)
    {
        timeoutSec = 1;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_index.find(fd);
    if (it == m_index.end())
    {
        // 连接还没登记过定时器，按新增处理
        Node *node = new Node;
        node->fd = fd;
        node->expire = time(nullptr) + timeoutSec;
        node->prev = nullptr;
        node->next = nullptr;
        insertLocked(node);
        m_index[fd] = node;
        return true;
    }
    Node *node = it->second;
    // 只更新到期时间，链表位置不变；如果新到期
    time_t newExpire = time(nullptr) + timeoutSec;
    if (node->expire == newExpire)
    {
        return true;
    }
    // 摘下来重新插入，维持升序
    detachLocked(node);
    node->expire = newExpire;
    insertLocked(node);
    return true;
}
void TimerList::remove(int fd)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_index.find(fd);
    // 原来写成 != 了：找到时反而直接返回，找不到时又去解引用 end()，必崩
    if (it == m_index.end())
    {
        return;
    }
    Node *node = it->second;
    detachLocked(node);
    m_index.erase(it);
    delete node;
}

void TimerList::tick()
{

    vector<std::pair<int, Callback>> expired;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopped)
        {
            return;
        }
        time_t now = time(nullptr);
        Node *cur = m_head.next;

        // 链表升序，遇到未到期的就可以停
        while (cur != &m_tail && cur->expire <= now)
        {
            Node *next = cur->next;
            expired.emplace_back(cur->fd, std::move(cur->cb));
            detachLocked(cur);
            m_index.erase(cur->fd);
            delete cur;
            cur = next;
        }
    }
    // 回调放在锁外执行：回调里可能调用 remove/adjust，持锁会自锁
    for (size_t i = 0; i < expired.size(); ++i)
    {
        if (expired[i].second)
        {
            expired[i].second(expired[i].first);
        }
    }
}
size_t TimerList::size() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_index.size();
}

void TimerList::stop()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_stopped = true;
}