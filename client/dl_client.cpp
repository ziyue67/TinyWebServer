/* 功能：多线程分段下载客户端
 *
 * 用法：
 *     ./dl_client <url> <输出文件> [线程数]
 *     例：./dl_client http://127.0.0.1:10086/download/big.bin out.bin 4
 *
 * 原理：
 * 1：先发一个 "Range: bytes=0-0" 探测请求，从 206 响应的 Content-Range 里拿到总长度；
 * 2：按线程数把文件切成等长的片，每个线程一条独立连接、发各自的 Range 请求；
 * 3：各线程用 pwrite 写到输出文件的对应偏移，所以互不干扰；
 * 4：主线程每 200ms 打印一次进度，全部完成后 fsync 落盘。
 *
 * 依赖服务端的 206 支持（见 event/myevent.cpp 的 download 分支）。
 * 服务端若不支持 Range，会自动退回单线程整份下载。
 *
 * HTTP 基础（URL 解析、连接、读响应头）见 client/http_client.h，与 ul_client 共用。
 */