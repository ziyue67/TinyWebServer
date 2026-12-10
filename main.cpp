// 主程序入口文件
// 创建WebFileServer实例化并且初始化服务器
// 主要流程：创建线程池---->初始化监听套接字---->初始化epoll---->注册监听套接字到epoll---->启动事件循环

#include "./fileserver/fileserver.h"

int main(void){

    WebServer webserver;

    /* 1：创建线程池 */
    int ret = webserver.createThreadPool(4);
    if(ret != 0){
        std::cout << outHead("error") << "创建线程池失败" << std::endl;
        return -1;
    }

    /* 2：初始化监听套接字 */
    int port = 12345;
    ret = webserver.createListenFd(port);
    if(ret != 0){
        std::cout << outHead("error") << "创建并初始化监听套接字失败" << std::endl;
        return -2;
    }

    /* 3：初始化epoll */
    ret = webserver.createEpoll();
    if(ret != 0){
        std::cout << outHead("error") << "初始化监听的epoll例程失败" << std::endl;
        return -3;
    }

    /* 4：注册监听套接字到epoll */
    ret = webserver.epollAddListenFd();
    if(ret != 0){
        std::cout << outHead("error") << "epoll 添加监听套接字失败" << std::endl;
        return -4;
    }

    /* 5：启动事件循环（开启监听并处理请求） */
    ret = webserver.waitEpoll();
    if(ret != 0){
        std::cout << outHead("error") << "epoll 例程监听失败" << std::endl;
        return -5;
    }
    
    return 0; // 正确退出
}
