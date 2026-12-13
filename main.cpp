// 主程序入口文件
// 精简版不用配置文件，参数全部走命令行（和 TinyWebServer 的做法一致）
//
// 用法：./main [-p 端口] [-t 线程数] [-i 空闲超时秒数]

#include <iostream>
#include <cstring>
#include <cstdlib>

#include "./fileserver/fileserver.h"
#include "./log/log.h"

int main(int argc, char *argv[])
{
    int port = 10086;
    int threadNum = 4;
    int idleTimeout = 60;
    LogLevel logLevel = LV_INFO; // 默认只输出 info 及以上，-l debug 可打开线程池明细

    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
        {
            std::cout << "用法：" << argv[0]
                      << " [-p 端口] [-t 线程数] [-i 空闲超时秒数] [-l info|warn|debug]" << std::endl;
            return 0;
        }
        else if ((strcmp(argv[i], "-p") == 0) && i + 1 < argc)
        {
            port = atoi(argv[++i]);
        }
        else if ((strcmp(argv[i], "-t") == 0) && i + 1 < argc)
        {
            threadNum = atoi(argv[++i]);
        }
        else if ((strcmp(argv[i], "-i") == 0) && i + 1 < argc)
        {
            idleTimeout = atoi(argv[++i]);
        }
        else if ((strcmp(argv[i], "-l") == 0) && i + 1 < argc)
        {
            std::string lv = argv[++i];
            if (lv == "debug")
            {
                logLevel = LV_DEBUG;
            }
            else if (lv == "warn")
            {
                logLevel = LV_WARN;
            }
            else
            {
                logLevel = LV_INFO;
            }
        }
        else
        {
            std::cout << "无法识别的参数：" << argv[i] << std::endl;
            return 1;
        }
    }

    // 日志先初始化文件，再接管标准流：原有的 std::cout << outHead(...) 也能落盘
    if (Log::instance().init("logs/webserver", logLevel, true, 8192, 500000))
    {
        Log::instance().attachToStdStreams();
    }

    LOGI << "WebFileServer 启动，日志级别 "
         << (logLevel == LV_DEBUG ? "debug" : (logLevel == LV_WARN ? "warn" : "info"));

    WebServer webserver;

    // 1：定时器 + 用户存储
    webserver.initModules(idleTimeout);

    // 2：线程池
    if (webserver.createThreadPool(threadNum) != 0)
    {
        LOGE << "创建线程池失败";
        return -1;
    }

    // 3：监听套接字
    if (webserver.createListenFd(port) != 0)
    {
        LOGE << "创建监听套接字失败";
        return -2;
    }

    // 4：epoll 实例
    if (webserver.createEpoll() != 0)
    {
        LOGE << "创建epoll失败";
        return -3;
    }

    // 5：注册监听套接字
    if (webserver.epollAddListenFd() != 0)
    {
        LOGE << "epoll 添加监听套接字失败";
        return -4;
    }

    // 6：注册统一事件源管道（原版漏掉的这一步，不接的话定时器永不触发）
    if (webserver.epollAddEventPipe() != 0)
    {
        LOGE << "建立统一事件源管道失败";
        return -5;
    }

    // 7：注册信号处理
    if (webserver.addHandleSig() != 0)
    {
        LOGE << "注册信号处理失败";
        return -6;
    }

    // 启动定时器心跳，之后由信号处理函数自动续期
    alarm(1);

    LOGI << "初始化完成，监听 0.0.0.0:" << port << " ，线程数 " << threadNum;

    // 8：事件循环
    webserver.waitEpoll();

    webserver.closeAllConnections();
    LOGI << "WebFileServer 已退出";
    Log::instance().shutdown();
    return 0;
}
