/* 功能：普通 TCP 下的 IO 薄封装
 *
 * 精简版去掉了 HTTPS，但事件处理代码沿用了扩展版的调用形式（connRead 等），
 * 这里用一行内联函数补齐，避免再去改 event 层那几百行。以后想加 TLS，
 * 换成扩展版 ssl/ssl_wrapper.cpp 即可，上层代码不用动。
 */

#ifndef IO_H
#define IO_H

#include <cstddef>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/sendfile.h>
#include <unistd.h>

inline int coonRead(int fd,char *buf,size_t len){   // 读取数据
    return (int)recv(fd, buf, len, 0);  // 读取数据
}
inline long connWrite(int fd, const char *buf, size_t len)   // 写入数据
{
    return (long)send(fd, buf, len, MSG_NOSIGNAL);   // MSG_NOSIGNAL 避免 SIGPIPE 信号
}

inline long connSendFile(int fd, int fileFd, off_t *offset, size_t count)  // 发送文件
{
    return (long)sendfile(fd, fileFd, offset, count);  // 发送文件
}

inline void connClose(int fd)  // 关闭连接
{
    shutdown(fd, SHUT_RDWR);  // 关闭读写
    close(fd); // 关闭文件描述符
}

#endif // IO_H