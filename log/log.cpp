#include "log.h"

#include <ctime>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>   // gettimeofday：日志行时间戳
#include <cstdio>       // snprintf
#include <iostream>

namespace
{
    // 取当前日期，返回 yyyyMMdd 形式的整数，便于直接比较是否跨天
    int todayInt()
    {
        time_t now = time(nullptr);
        struct tm tmv;
        localtime_r(&now, &tmv);
        return (tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 + tmv.tm_mday;
    }
    // 递归创建目录（mkdir -p 的等价实现），已存在视为成功
    bool mkedDirs(const string &path)
    {
        if (path.empty())
        {
            return true;
        }
        string cur;
        for (size_t i = 0; i < path.size(); i++) // 遍历每个字符
        {
            cur.push_back(path[i]);
            if (path[i] == '/' || i + 1 == path.size())
            {
                string dir = cur;
                // 去掉结尾的斜杠
                while (dir.size() > 1 && dir[dir.size() - 1] == '/')
                {
                    dir.pop_back();
                }
                if (dir.empty())
                {
                    continue;
                }
                struct stat st;
                if (stat(dir.c_str(), &st) == 0)
                {
                    if (!S_ISDIR(st.st_mode))
                    {
                        return false; // 已存在但不是目录
                    }
                    continue; // 已存在且是目录，继续
                }
                // 目录可能刚被别的进程建好，EEXIST 不算失败
                if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST)
                {
                    return false; // 创建失败
                }
            }
        }
        return true;
    }

    // 从日志文本里粗略识别等级：原代码的 outHead() 已经在行首写了 [erro]/[info] 这类标记
    LogLevel sniffLevel(const string &line)
    {
        // 只认 "[erro]" 会把它判成 DEBUG，等级为 INFO 时错误日志被整条丢掉
        if (line.find("[erro]") != string::npos || line.find("[error]") != string::npos)
        {
            return LV_ERROR;
        }
        if (line.find("[warn]") != string::npos)
        {
            return LV_WARN;
        }
        if (line.find("[debu]") != string::npos)
        {
            return LV_DEBUG;
        }
        return LV_INFO;
    }
// 日志级别 -> 前缀里的标记串
const char *levelName(LogLevel lv)
{
    switch (lv)
    {
    case LV_DEBUG:
        return "debu";
    case LV_WARN:
        return "warn";
    case LV_ERROR:
    case LV_FATAL:
        return "erro";
    case LV_INFO:
    default:
        return "info";
    }
}

// 日志行前缀：时:分:秒.微秒 年-月-日 [级别]:
string linePrefix(LogLevel lv)
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    struct tm tmv;
    localtime_r(&tv.tv_sec, &tmv);
    char stamp[64] = {0};
    snprintf(stamp, sizeof(stamp), "%02d:%02d:%02d.%06ld %d-%02d-%02d [%s]: ",
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (long)tv.tv_usec,
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, levelName(lv));
    return stamp;
}

// 从 cout 抓来的文本已经自带 outHead 的 "时间 [级别]: " 前缀，不能再加一层
bool alreadyHasPrefix(const string &msg)
{
    return msg.find("[erro]") != string::npos ||
           msg.find("[error]") != string::npos ||
           msg.find("[info]") != string::npos ||
           msg.find("[warn]") != string::npos ||
           msg.find("[debu]") != string::npos ||
           msg.find("[init]") != string::npos;
}

}
// ---------------------------------------------------------------------------
// 标准流接管缓冲区：一份数据同时写到控制台和日志队列
// ---------------------------------------------------------------------------
// 每线程攒自己的一份整行缓冲：cout 的多个 << 会被拼成一整行再落盘
static thread_local string t_line;
// 本线程是否正在向外分发（分发会回写标准流，必须短路防无限递归）
static thread_local bool t_inDispatch = false;

class LogStreamBuf : public streambuf
{
public:
    explicit LogStreamBuf(streambuf *sink, size_t bufsize = 4096)
        : m_sink(sink), m_cap(bufsize)
    {
    }

    // 把缓冲区里残留的数据对外刷一次（detach / 进程退出时会用到）
    void flushPending()
    {
        sync();
    }

protected:
    // 按行落盘，不再用共享的 pptr/pbump。
    // 否则 cout << a << b << c 会被拆成多次 xsputn，多线程下字符互相插进对方半行，
    // 且共享 pptr 可能被推到 pbase 之前，表现为 ASan heap-buffer-overflow。
    streamsize xsputn(const char *s, streamsize n) override
    {
        for (streamsize i = 0; i < n; ++i)
        {
            t_line.push_back(s[i]);
            if (s[i] == '\n')
            {
                emitLine();
            }
            else if (t_line.size() >= m_cap)
            {
                emitLine(); // 超长无换行的单行先切一刀，防内存无限增长
            }
        }
        return n;
    }

    int_type overflow(int_type ch) override
    {
        if (ch == traits_type::eof())
        {
            return traits_type::not_eof(ch);
        }
        char one = static_cast<char>(ch);
        return xsputn(&one, 1) == 1 ? ch : traits_type::eof();
    }

    int sync() override
    {
        // 本线程还有没换行的残留，先吐出去（std::flush / 进程退出走到这里）
        if (!t_line.empty())
        {
            emitLine();
        }
        return 0;
    }

private:
    void emitLine()
    {
        // 递归锁：分发路径可能再次写标准流（cout 与 cerr 共用本缓冲区，cerr 还是 unitbuf）
        std::lock_guard<std::recursive_mutex> lk(m_mtx);
        if (t_line.empty())
        {
            return;
        }
        if (t_inDispatch)
        {
            t_line.clear(); // 本线程正在分发，丢掉这段，防无限递归与重复落盘
            return;
        }

        t_inDispatch = true;
        if (m_sink != nullptr)
        {
            m_sink->sputn(t_line.data(), static_cast<streamsize>(t_line.size()));
            m_sink->pubsync();
        }
        Log::instance().write(sniffLevel(t_line), t_line.c_str());
        t_inDispatch = false;

        t_line.clear();
    }

    streambuf *m_sink;              // 原来的控制台缓冲区
    std::recursive_mutex m_mtx;     // 串行化整行输出
    size_t m_cap;                   // 单行字节上限
};

// ---------------------------------------------------------------------------
// Log 单例
// ---------------------------------------------------------------------------
Log &Log::instance()
{
    static Log inst; // C++11 起局部静态变量初始化是线程安全的
    return inst;
}

Log::Log()
    : m_fp(nullptr), m_level(LV_INFO), m_maxLines(500000),
      m_lines(0), m_today(0), m_seq(0),
      m_async(true), m_queue(new BlockQueue<string>(8192)), m_running(false),
      m_dropped(0), m_teeBuf(nullptr), m_oldCout(nullptr), m_oldCerr(nullptr)
{
}

Log::~Log()
{
    detachFromStdStreams();
    shutdown();
}
LogLevel logLevelFromString(const string &text)
{
    if (text == "debug" || text == "DEBU")
    {
        return LV_DEBUG;
    }
    if (text == "warn" || text == "WARN")
    {
        return LV_WARN;
    }
    if (text == "error" || text == "ERRO")
    {
        return LV_ERROR;
    }
    if (text == "fatal" || text == "FATA")
    {
        return LV_FATAL;
    }
    return LV_INFO;
}
bool Log::init(const string &basePath, LogLevel level, bool async,
               size_t queueSize, long maxLines)
{
    std::lock_guard<std::mutex> lk(m_mutex);

    m_basePath = basePath;
    m_level = level;
    m_maxLines = maxLines;
    m_async = async;
    m_seq = 0;
    m_lines = 0;
    m_today = todayInt();

    // 队列容量在构造时固定，这里只在需要更大容量时重建一个
    if (queueSize > 0 && queueSize != 8192)
    {
        m_queue->close();
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        m_running = false;
        m_queue.reset(new BlockQueue<string>(queueSize));
    }

    if (!openFileLocked(true))
    {
        return false;
    }

    if (m_async && !m_running)
    {
        m_running = true;
        m_thread = std::thread(&Log::asyncWorker, this);
    }
    return true;
}

bool Log::openFileLocked(bool appendDateSuffix) 
{ // 调用前需持有 m_mutex
    if (m_fp != nullptr)
    {
        fflush(m_fp);
        fclose(m_fp);
        m_fp = nullptr;
    }
    // 文件名：前缀 + .yyyyMMdd + [.序号] + .log
    char datePart[16] = {0};
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    // 用 snprintf 限长；点号由下面的 path += "." 补，格式串里不用再带
    snprintf(datePart, sizeof(datePart), "%04d%02d%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    string path = m_basePath;
    if (appendDateSuffix)
    {
        path += ".";
        path += datePart;
    }
    if (m_seq > 0)
    {
        path += "." + to_string(m_seq);
    }
    path += ".log";
    // 确保前缀里的目录存在
    string::size_type slash = m_basePath.rfind('/');
    if (slash != string::npos)
    {
        mkedDirs(m_basePath.substr(0, slash));
    }
    m_fp = fopen(path.c_str(), "a");
    // 原写成 if (m_fp = nullptr)：把刚打开的文件句柄覆盖成空指针，
    // 于是 fopen 失败也发现不了、成功也全被丢掉，一行日志都写不出去
    if (m_fp == nullptr)
    {
        return false;
    }
    m_curPath = path;
    m_lines = 0;
    m_today = todayInt();
    return true;
}
bool Log::rotateIfNeededLocked(){   // 调用前需持有 m_mutex
    // 按本地参考版：文件没打开就顺手打开；原来 return false 会让日志从此再也写不出去
    if(m_fp == nullptr){
        return openFileLocked(true);
    }
    // 1：跨天换文件
    int todat = todayInt();
    if(todat !=m_today){
        m_seq = 0;
        return openFileLocked(true);
    }
    // 2：单文件超行数上限
    if(m_maxLines >0 &&m_lines >=m_maxLines){
        ++m_seq;
        return openFileLocked(false);
    }
    return true;
}

void Log::writeToFileLocked(const string &msg){
    if(m_fp ==nullptr){
        return;
    }
    fwrite(msg.data(), 1, msg.size(), m_fp);
    // 内容本身通常已带换行（std::endl），这里只在缺失时补一个
    if(msg.empty()||msg[msg.size()-1] !='\n'){
        fputc('\n', m_fp);
    }
    ++m_lines;
    if(!m_async){
        fflush(m_fp);
    }
}

void Log::write(LogLevel level, const string &msg){
    if(level <m_level ||msg.empty()){
        return;
    }
    // 统一加前缀：时间戳 + 级别。从 cout 抓来的文本自带 outHead 前缀，不重复加
    
    string line = msg;
    if(!alreadyHasPrefix(line)){
        line = linePrefix(level) + line;
    }
    if(!m_async){
        std::lock_guard<std::mutex> lk(m_mutex);
        if(!rotateIfNeededLocked()){
            return;
        }
        writeToFileLocked(line);
        // 原来少了这句：同步写完还往下走，又往异步队列塞一份
        return;
    }
    // 异步模式：队列满直接丢弃并计数，不让日志拖住业务线程
    if(!m_queue->tryPush(line)){
        ++m_dropped;
    }
}

void Log::asyncWorker(){
    string msg;
    unsigned long sinceFlush = 0;
    // pop 在队列关闭且为空时返回 false，据此退出线程
    while(m_queue->pop(msg)){
        // 必须用一层内嵌作用域把锁释放掉：
        // 下面 flush 那段还要再锁同一个 m_mutex，std::mutex 不可重入，会死锁
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (!rotateIfNeededLocked())
            {
               continue; // 轮转失败，丢弃本条日志
            }
            writeToFileLocked(msg);
        }
        // 攒够一批或队列暂时空了才刷盘，避免每条都 fsync 级别抖动
        if(++sinceFlush >=256 ||m_queue->empty()){
            std::lock_guard<std::mutex> lk(m_mutex);
            if(m_fp !=nullptr){
                fflush(m_fp);
            }
            sinceFlush = 0;
        }
    }
}

void Log::flush(){
    if(m_fp!=nullptr){
        std::lock_guard<std::mutex> lk(m_mutex);
        fflush(m_fp);
    }
}

void Log::attachToStdStreams(){
    if(m_teeBuf !=nullptr){
        return; // 已经接管过了
    }
    // 先记录原来的缓冲区，再接管
    m_oldCout = cout.rdbuf();
    m_oldCerr = cerr.rdbuf();
    m_teeBuf = new LogStreamBuf(m_oldCout);
    cout.rdbuf(m_teeBuf);
    cerr.rdbuf(m_teeBuf);
}

void Log::detachFromStdStreams(){
    // 原来写成 != nullptr：已经接管时直接返回（不还原、不释放），
    // 没接管时反而去解引用空指针，进程一退出就段错误
    if (m_teeBuf == nullptr)
    {
        return;
    }
    // 把缓冲区残留数据刷出去，再还原标准流
    m_teeBuf->flushPending();
    cout.rdbuf(m_oldCout);
    cerr.rdbuf(m_oldCerr);
    delete m_teeBuf;
    m_teeBuf = nullptr;
}

void Log::shutdown(){
    detachFromStdStreams();
    // 1：关闭队列，唤醒写线程s
    m_queue->close();
    if(m_thread.joinable()){
        m_thread.join();
    }
    m_running = false;
    std::lock_guard<std::mutex> lk(m_mutex);
    if(m_fp !=nullptr){
        fflush(m_fp);
        fclose(m_fp);
        m_fp = nullptr;
    }
}