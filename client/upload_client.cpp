/* 功能：断点续传上传客户端（C++ 版）
 *
 * 用法：
 *     ./ul_client <url> <本地文件> [分片字节数] [重试次数]
 *     例：./ul_client http://127.0.0.1:10086 big.iso 1048576 3
 *
 * 相比 scripts/upload_resumable.sh 修掉的两个问题：
 *   1：不再依赖 bash / curl / dd，纯 POSIX，Linux 与 WSL 都能直接跑；
 *   2：每个分片独立重试（指数退避），某一片抖动不会让整个文件从头再传。
 *
 * 与服务端的约定（见 event/myevent.cpp 的 upload 分支）：
 *     GET  /upload/status?hash=xxx                     → 纯文本，返回已接收字节数
 *     POST /upload?hash=x&name=y&total=N&start=S       → 纯文本，以 "OK" 开头表示成功
 *
 * 服务端只接受连续分片（start 必须等于它已有的字节数），所以这里顺序发送，
 * 不存在并发写入同一文件的问题。
 *
 * HTTP 基础（URL 解析、连接、读响应）见 client/http_client.h，与 dl_client 共用。
 */
