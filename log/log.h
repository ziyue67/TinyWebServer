/* 功能：服务器日志模块
 *
 * 解决的问题：
 * 原项目所有输出都是 std::cout 直接打控制台，进程一退出日志全丢，也没法按时间
 * 或等级过滤。TinyWebServer 那套 log 模块的定位就是这个，这里按同样的思路实现。
 *
 * 两条接入路径，互不冲突：
 * 1：原代码那 200 多处 std::cout << outHead("info") << ... 一行都不用改。
 *    attachToStdStreams() 会把 std::cout / std::cerr 的缓冲区换成 TeeStreamBuf，
 *    数据既打到控制台，也整行进入日志队列落盘；
 * 2：新写的代码（定时器、配置、数据库）直接用 LOGI << ... 这种流式宏。
 *
 * 落盘策略：异步线程 + 有界队列。队列满时丢日志并计数，绝不阻塞业务线程。
 * 滚动策略：跨天自动换文件；单文件超行数上限时按序号递增换文件。
 */

#ifndef LOG_H
#define LOG_H

#include <string>
#include <sstream> // 字符串流
#include <mutex>
#include <thread>
#include <memory>
#include <cstdio>
using namespace std;
#include "blockqueue.h" // 有界阻塞队列
// 日志等级，数值越大越严重；低于当前等级的日志直接被丢弃
enum LogLevel
{
    LV_DEBUG = 0,
    LV_INFO = 1,
    LV_WARN = 2,
    LV_ERROR = 3,
    LV_FATAL = 4
};

class LogStreamBuf; // 标准流接管用的缓冲区，实现在 log.cpp 内

class Log
{
public:
    static Log &instance(); // 单例模式
    // 初始化日志文件
    // basePath   日志文件前缀，例如 "logs/webserver"，实际文件为 logs/webserver.20261205.log
    // level      输出等级下限
    // async      true 走异步线程，false 直接同步写（调试用）
    // queueSize  异步队列容量
    // maxLines   单文件行数上限，<=0 表示不按行数滚动
    bool init(const string &basePath,
              LogLevel = LV_INFO,
              bool async = true,
              size_t queueSize = 8192,
              long maxLines = 5000000);
    // 接管 std::cout / std::cerr，使原有的 std::cout 输出也能落盘
    void attachToStdStreams();
    void detachFromStdStreams(); // 恢复 std::cout / std::cerr 原缓冲区
    // 直接写日志，异步模式下会入队；同步模式下直接
    void write(LogLevel level, const char *msg);
    void flush(); // 刷新缓冲区，确保日志落盘
    // 停止异步线程并关闭文件；可重复调用
    void shutdown();
    LogLevel level() const { return m_level; } // 当前输出等级下限
    // 运行期调整输出等级（配置加载后才知道该用什么等级）
    void setLevel(LogLevel level) { m_level = level; }
    bool isReady() const { return m_fp != nullptr; }

private:
    Log();
    ~Log();
    Log(const Log &) = delete;
    Log &operator=(const Log &) = delete;

    // 按天或按行数切换文件，调用前需持有 m_mutex
    bool rotateIfNeededLocked();
    // 打开新的日志文件，调用前需持有 m_mutex
    bool openFileLocked(bool appendDateSuffix);
    // 异步线程主体
    void asyncWorker();

    // 真正把一行写进文件
    void writeToFIleLocker(const string &msg);

    string m_basePath; // 文件名前缀
    string m_curPath;  // 当前实际文件路径
    FILE *m_fp;        // 当前文件句柄
    LogLevel m_level;  // 等级下限
    long m_maxLines;   // 单文件最大行数
    long m_lines;      // 当前文件已写行数
    int m_today;       // 当前文件对应的日期（yyyyMMdd）
    int m_seq;         // 当前文件序号（超过最大行数时递增）

    bool m_async;                           // 是否异步写入
    unique_ptr<BlockQuene<string>> m_queue; // 异步队列
    thread m_thread;                        // 异步线程
    bool m_running;                         // 异步线程是否运行中
    std::mutex m_mutex;                     // 互斥锁，保护文件句柄和行数等成员变量
    unsigned long m_dropped;                // 异步队列满时丢弃的日志条数
    LogStreamBuf *m_streamBuf;              // 标准流接管用的缓冲区
    streambuf *m_oldCoutBuf;                // std::cout 原缓冲区
    streambuf *m_oldCerrBuf;                // std::cerr 原缓冲区

    friend class LogStreamBuf; // 让缓冲区类访问私有成员
};

// 流式日志行：构造时记录等级，析构时提交
// 用法：LOGI << "监听端口 " << port;
class LogLine
{
public:
    explicit LogLine(LogLevel level) : m_level(level), m_skip(false)
    {
        if (level < Log::instance().level())
        {
            m_skip = true;
        }
    }
    ~LogLine()
    {
        if(!m_skip){
            Log::instance().write(m_level,m_ss.str().c_str());  // 写日志
        }
    }
    template <typename T>
    LogLine &operator<<(const T &val){ // 流式输出
        if(!m_skip){
            m_ss << val;  // 写入字符串流
        }
        return *this; // 返回自身，支持链式调用
    }
    // 兼容 std::endl 这类操纵器
    LogLine &operator<<(ostream &(*manip)(ostream &)){
        if(!m_skip){
            m_ss << manip;  // 写入字符串流
        }
        return *this; // 返回自身，支持链式调用
    }

private:
    LogLevel m_level;
    bool m_skip; // 当前等级低于全局等级，析构时直接丢弃
    ostringstream m_ss;
};
// 等级宏：LOGD / LOGI / LOGW / LOGE / LOGF
#define LOGD LogLine(LV_DEBUG)
#define LOGI LogLine(LV_INFO)
#define LOGW LogLine(LV_WARN)
#define LOGE LogLine(LV_ERROR)
#define LOGF LogLine(LV_FATAL)

// 便捷初始化：老代码里 outHead() 的等级字符串 -> LogLevel
LogLevel logLevelFromString(const std::string &text);
#endif