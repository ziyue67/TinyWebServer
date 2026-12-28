# WbeFileServer 项目介绍

WbeFileServer 是一个基于 Linux `epoll` 与 C++ 实现的轻量级 Web 文件服务器。项目采用“单线程 I/O 事件循环 + 固定大小线程池”的 Reactor 模型，不依赖第三方网络库，直接基于 POSIX Socket 实现 HTTP 解析、文件管理、用户认证与断点续传，配套的图形客户端位于独立仓库 **QtWbServerLinet**。

## 1. 项目背景

- **实践导向**：以“从零实现一个可用的文件服务器”为目标，覆盖 `epoll`、非阻塞 I/O、边缘触发、线程池、HTTP 协议解析、文件传输、SQLite 持久化与统一事件源定时器等系统编程要点。
- **零第三方网络依赖**：事件循环、线程池、HTTP 报文状态机、文件收发全部自行实现；仅用户数据库使用系统库 SQLite3。
- **功能完整的文件服务**：支持用户注册 / 登录 / 注销（会话 Cookie）、带权限校验的文件列表与网页上传、支持 `Range` 的断点下载、`multipart` 表单上传，以及面向客户端的分片续传上传接口。
- **平台约束**：依赖 `<sys/epoll.h>`、`sendfile`、`pthread` 等 Linux 接口，仅可在 Linux 环境编译运行；仓库附带的 Visual Studio 工程仅用于代码阅读与编辑。

## 2. 主要用途

1. **局域网文件共享**：在 Linux 主机启动服务后，浏览器访问 `http://<主机IP>:10086/`，注册登录后可查看文件列表、上传、下载（支持断点续传）与删除文件。
2. **HTTP / 网络编程学习**：完整呈现 `epoll` 边缘触发 + 非阻塞套接字 + 线程池 + `EPOLLONESHOT`、HTTP 状态机、Unix 信号统一事件源、`sendfile` 零拷贝、SQLite 用户认证等实现。
3. **断点续传协议服务端**：提供 `/upload/status`、`POST /upload`、`/upload/abort` 分片续传接口，供 QtWbServerLinet 等客户端调用，也可用 `curl` 等工具直接验证。

## 3. 核心功能

| 功能 | 说明 |
| --- | --- |
| 文件列表 | `GET /` 或 `/filelist`：校验会话后读取 `html/filelist.html` 模板，列出 `filedir/` 下文件名、大小与下载 / 删除链接；导航栏显示当前用户与退出，未登录显示登录 / 注册链接 |
| 用户注册 / 登录 / 注销 | 表单经 `UserAuth`（SQLite）校验；登录成功创建内存会话并下发 `HttpOnly` Cookie `sessionid`；注册成功跳转登录页；`/logout` 销毁会话并清除 Cookie |
| 网页上传 | 已登录用户 `POST /upload`（`multipart/form-data`）：解析边界、分片头与内容，以“截断后追加”方式边收边写入 `filedir/<文件名>`，完成后 302 回文件列表；网页端断点续传还会流式计算整文件 MD5 并随分片提交 |
| 断点续传上传 | 进度查询、分片上传与取消上传均需登录会话；`GET /upload/status?hash=` 查询已收区间；`POST /upload?hash=&name=&total=&start=[&md5=]` 上传原始分片（可选全文件 MD5 校验，网页/Qt/CLI 客户端都会携带）；`POST/DELETE /upload/abort?hash=` 清理断点；由 `UploadManager` 保障乱序、并发与完整性校验 |
| 文件下载 | `GET /download/<文件名>`（需登录，未登录 302 到 `/login`）：按扩展名生成 `Content-Type`，支持单区间 `Range` 请求并返回 `206` 与 `Content-Range`，起点越界返回 `416`，普通请求返回 `200`，正文由 `sendfile` 发送 |
| 文件删除 | `POST /delete/<文件名>`（也接受 `DELETE`，需登录）：路径归一后删除 `filedir` 下文件，随后 302 重定向回列表；`GET` 调用返回 `405`，未登录跳转 `/login` |
| 空闲连接回收 | `SIGALRM` 每秒触发统一事件源，驱动定时器链表关闭超过空闲超时的连接（默认 60 秒，可由 `-i` 调整） |
| 异步日志 | `Log` 模块支持 DEBUG～FATAL 级别、异步队列落盘、按天 / 按行滚动，并接管 `std::cout` / `std::cerr`，原有控制台输出同步写入 `logs/` |
| 命令行配置 | `-p` 端口（默认 10086）、`-t` 线程数（默认 4）、`-i` 空闲超时秒数（默认 60）、`-l` 日志级别（`info` / `warn` / `debug`） |

## 4. 系统架构与模块结构

### 4.1 总体架构

```mermaid
flowchart TB
    subgraph APP["接入与调度"]
        M["main.cpp<br/>命令行解析、日志初始化、组装启动"]
        W["WebServer<br/>监听套接字、epoll 实例、事件循环、信号与定时器"]
    end
    subgraph CONC["事件与并发"]
        EV["事件族<br/>AcceptConn / HandleRecv / HandleSend / HandleSig"]
        TP["ThreadPool<br/>任务队列 + 信号量 + 工作线程"]
    end
    subgraph BIZ["协议与业务"]
        MSG["message<br/>Request / Response 状态与字段"]
        AUTH["db / UserAuth<br/>SQLite 用户表、注册登录校验"]
        UP["upload / UploadManager<br/>区间记录、分片落盘、合并"]
        HTTP["http<br/>路径与表单工具、MIME 映射"]
    end
    subgraph RES["资源与支撑"]
        HTML["html/ 模板<br/>filelist / login / register"]
        FS[("filedir/ 与 filedir/.upload/")]
        LOG["log/ 异步日志"]
        TIMER["timer/ 升序双向链表定时器"]
    end
    M --> W
    W --> EV
    W --> TP
    TP --> EV
    EV --> MSG
    EV --> AUTH
    EV --> UP
    EV --> HTTP
    EV --> HTML
    EV --> FS
    EV --> TIMER
    W --> AUTH
    W --> UP
    M --> LOG
```

`main.cpp` 负责参数解析与启动顺序；`WebServer` 在单线程中运行 `epoll_wait` 并分发事件，具体读写与文件操作由线程池执行；事件处理类通过 `message` 中的请求 / 响应对象保存跨事件进度，并调用认证、上传、HTTP 工具、模板与文件系统完成业务。

### 4.2 目录与模块

| 模块 | 关键文件 | 职责 |
| --- | --- | --- |
| 入口 | `main.cpp`、`makefile`、`build.sh` | 解析命令行参数，初始化日志，依次完成模块初始化 / 线程池 / 监听 / epoll / 信号管道 / 信号注册，启动心跳并进入事件循环 |
| 服务器主体 | `fileserver/fileserver.h/.cpp` | `WebServer`：创建监听套接字（`SO_REUSEADDR`、`listen(SOMAXCONN)`）、`epoll_create1`、注册监听套接字、建立 `socketpair` 统一事件源、注册 `SIGINT` / `SIGTERM` / `SIGALRM`、`initModules`、事件分发、退出时关闭全部连接 |
| 事件处理 | `event/myevent.h/.cpp` | `EventBase` 与 `FdStatusMap` 线程安全状态表；`AcceptConn` 接受连接并登记定时器；`HandleRecv` 解析请求并分发业务；`HandleSend` 构建并发送响应；`HandleSig` 处理管道信号并驱动定时器；`closeConnection` / `closeAll` 统一回收连接 |
| 消息模型 | `message/message.h` | `Request` / `Response` 及 `MSGSTATUS`、`MSGBODYTYPE`、`FILEMSGBODYSTATUS`；保存请求行、头部、表单字段、会话 token、`Range`、原始查询串、认证结果等 |
| 线程池 | `threadpool/threadpool.h/.cpp` | 互斥量 + 信号量保护的任务队列，工作线程循环取出 `EventBase*` 执行 `process()` 并释放 |
| 定时器 | `timer/lst_timer.h/.cpp` | `TimerList`：带头尾哨兵的升序双向链表 + `fd → 节点` 索引，支持 `add` / `adjust` / `remove` / `tick` / `stop`，内部带互斥量 |
| 用户认证 | `db/user_auth.h/.cpp`、`db/schema.sql` | `UserAuth` 单例：打开 SQLite 数据库（WAL 模式）、建表、注册与登录校验、加盐散列；`schema.sql` 为 MySQL 表结构参考脚本（当前运行时不使用） |
| 断点续传 | `upload/upload_session.h/.cpp` | `UploadManager` 单例：`writeChunk`、`receivedRanges`、`receivedBytes`、`totalSize`、`abort`、`cleanupStale`；以 hash 为键维护 `.part` / `.meta` / `.ranges` |
| HTTP 工具 | `http/http_util.h/.cpp`、`http/mime.h/.cpp` | URL 解码、表单解析、去查询串、受限根目录的路径归一化 `resolveUnderRoot`、Cookie 取值、HTML 转义；扩展名到 MIME 类型的表驱动映射 |
| 日志 | `log/log.h/.cpp`、`log/blockqueue.h` | `Log` 单例：分级过滤、异步线程 + 有界阻塞队列、按天 / 按行滚动、流式宏 `LOGI` 等、接管标准输出流 |
| 通用工具 | `utils/utils.h/.cpp`、`utils/io.h`、`utils/hash.h` | `outHead` 日志前缀、`epoll` 注册 / 修改 / 删除与非阻塞封装；`connWrite` / `connSendFile` / `connClose` 薄封装；加盐散列与随机十六进制串 |
| 页面与存储 | `html/`、`filedir/`、`images/` | `filelist.html`（含 `<!--filelist_label-->`、`<!--nav_right-->` 占位）、`login.html`、`register.html`（含 `<!--error-->` 占位）；`filedir/` 为运行时文件目录；`images/` 为预留目录 |

### 4.3 核心数据结构与状态

- **`MSGSTATUS`**：`HANDLE_INIT` → `HANDLE_HEAD` → `HANDLE_BODY` → `HADNLE_COMPLATE`（源码拼写如此），异常为 `HANDLE_ERROR`；请求侧表示解析进度，响应侧表示发送进度。
- **`FILEMSGBODYSTATUS`**：`FILE_BEGIN_FLAG` → `FILE_HEAD` → `FILE_CONTENT` → `FILE_COMPLATE`，描述 `multipart` 请求体解析阶段。
- **`MSGBODYTYPE`**：`HTML_TYPE`（用 `send` 发送正文）、`FILE_TYPE`（用 `sendfile` 发送文件）、`EMPTY_TYPE`（空响应体）。
- **`FdStatusMap<T>`**：按文件描述符索引的状态表模板，内部互斥量保护插入、删除与遍历；`Request` / `Response` 各持一张，配合 `EPOLLONESHOT` 保证同一连接同一时刻只被一个工作线程处理。
- **会话表**：`unordered_map<token, username>` 加互斥量保护；登录时写入、请求时按 Cookie 查询、注销时删除，仅保存在进程内存中。
- **用户表**：SQLite 数据库 `db/users.db` 中的 `user(id, username UNIQUE, salt, passwd, created_at)`；账号为 3～32 位字母 / 数字 / 下划线，口令 6～64 位，每个用户使用独立随机盐。
- **上传三件套**：`filedir/.upload/<hash>.part`（分片数据）、`<hash>.meta`（`文件名 \t 总字节数`）、`<hash>.ranges`（升序、不重叠、相邻合并的闭区间）。

## 5. 系统流程及分步解析

> 流程图使用 Mermaid 语法，在 Typora、GitHub 或安装了 Mermaid 插件的 VS Code 中可直接渲染；不渲染时以下分步解析同样完整。

### 5.1 启动与初始化流程

```mermaid
flowchart TD
    A["main 解析命令行参数<br/>-p 端口 / -t 线程数 / -i 超时 / -l 日志级别"] --> B["Log::init 初始化日志并接管标准流"]
    B --> C["WebServer::initModules<br/>创建 TimerList、初始化 UserAuth 与 UploadManager、清理超 24 小时断点"]
    C --> D["createThreadPool 创建线程池"]
    D --> E["createListenFd 创建并监听套接字"]
    E --> F["createEpoll 创建 epoll 实例并绑定全局 epollFd"]
    F --> G["epollAddListenFd 非阻塞 + ET 注册监听套接字"]
    G --> H["epollAddEventPipe 建立 socketpair，读端以 ET + ONESHOT 注册"]
    H --> I["addHandleSig 注册 SIGINT / SIGTERM / SIGALRM"]
    I --> J["alarm(1) 启动心跳，进入 waitEpoll 事件循环"]
    J --> K["收到 SIGINT / SIGTERM 时 isStop 置真，退出循环"]
    K --> L["closeAllConnections 关闭全部连接，Log::shutdown 落盘退出"]
```

1. **命令行解析**：`-p` 端口（默认 `10086`）、`-t` 线程数（默认 `4`）、`-i` 空闲超时秒数（默认 `60`）、`-l` 日志级别（`info` / `warn` / `debug`），`-h` 打印用法；无法识别的参数直接报错退出。
2. **日志初始化**：`Log::init("logs/webserver", level, true, 8192, 500000)` 打开日志文件，成功则 `attachToStdStreams()` 接管 `cout` / `cerr`，使原有输出同时落盘。
3. **模块初始化**：`initModules(idleTimeout)` 创建 `TimerList` 并注入默认超时，`UserAuth::init("db/users.db")` 打开 SQLite，`UploadManager::init("filedir/.upload")` 创建暂存目录并清理超过 24 小时的未完成上传。
4. **创建线程池与监听**：依次执行 `createThreadPool`、`createListenFd`（`SO_REUSEADDR`、`listen(SOMAXCONN)`）、`createEpoll`（`epoll_create1(EPOLL_CLOEXEC)` 并调用 `bindEpollFd`）、`epollAddListenFd`（监听套接字非阻塞 + `EPOLLIN` / `EPOLLET`）。
5. **统一事件源与信号注册**：`epollAddEventPipe()` 创建 `socketpair` 并把读端以 `EPOLLIN` + `EPOLLET` + `EPOLLONESHOT` 加入 `epoll`；`addHandleSig()` 为 `SIGINT`、`SIGTERM`、`SIGALRM` 安装 `setSigHandler`；随后 `alarm(1)` 启动每秒心跳。
6. **进入与退出事件循环**：`waitEpoll()` 阻塞在 `epoll_wait(..., -1)`，按事件构造 `AcceptConn` / `HandleSig` / `HandleRecv` / `HandleSend` 任务投入线程池；收到终止信号后退出循环，`closeAllConnections()` 关闭全部连接并 `Log::shutdown()` 退出。

### 5.2 请求处理总体流程

```mermaid
sequenceDiagram
    autonumber
    participant C as 客户端
    participant E as epoll 事件循环（主线程）
    participant T as 线程池工作线程
    participant S as 服务端资源（filedir / html / SQLite）

    C->>E: TCP 连接请求
    E->>T: 投递 AcceptConn 任务
    T->>T: 循环 accept 到 EAGAIN，非阻塞并注册 ET + ONESHOT，登记空闲定时器
    C->>E: 发送 HTTP 请求
    E->>T: 投递 HandleRecv 任务
    T->>T: 循环 recv、刷新连接定时器、按状态机解析请求
    alt 业务处理
        T->>S: 查询 / 写入用户、文件、上传区间或会话
    end
    T->>E: 记录响应路径，注册 EPOLLONESHOT + EPOLLOUT
    E->>T: 投递 HandleSend 任务
    T->>T: 构建响应头与响应体
    T->>C: send 响应头，send 或 sendfile 发送正文
    T->>E: 完成后仅保留可读监听，等待下一次请求
```

1. **接受连接**：`AcceptConn::process()` 循环 `accept` 直到 `EAGAIN`，忽略 `EINTR`；新连接设为非阻塞并以 `EPOLLIN` + `EPOLLET` + `EPOLLONESHOT` 注册，同时在 `TimerList` 中登记空闲超时回调。
2. **读取与分发**：`HandleRecv::process()` 循环 `recv`，收到数据即刷新该连接的空闲定时器，按 `HANDLE_INIT → HANDLE_HEAD → HANDLE_BODY` 解析；遇到 `EAGAIN` 重新挂可读事件等待下次数据。
3. **构建响应**：请求处理完毕后把响应资源路径写入 `responseStatus[fd].bodyFileName`（如 `/`、`/download/xxx`、`/login`），调用 `modifyWaitFd` 改为监听可写并重置 `EPOLLONESHOT`。
4. **发送响应**：可写事件触发 `HandleSend`，解析操作类型并生成响应；按 `bodyType` 发送 HTML、文件或空体；遇到 `EAGAIN` 保留进度重新监听可写，发送完毕后恢复仅可读监听以复用长连接。
5. **释放连接**：客户端关闭、解析出错或空闲超时时统一走 `EventBase::closeConnection()`：移除定时器、清理两张状态表、从 `epoll` 注销并关闭套接字；进程退出时 `closeAll()` 批量执行。

### 5.3 注册、登录与会话流程

1. **注册**：`GET /register` 读取 `html/register.html` 返回表单。`POST /register`（`application/x-www-form-urlencoded`）由 `handleFormSubmit` 解析 `username`、`password`、`password2`；两次密码不一致或 `UserAuth::registerUser` 失败时，把错误信息填入 `<!--error-->` 重新返回注册页；成功后 302 跳转 `/login`。
2. **登录**：`GET /login` 返回登录页。`POST /login` 调用 `UserAuth::checkUser` 校验；成功后 `createSession` 生成 32 位十六进制随机 token 存入会话表，响应 `302 Location: /` 并附带 `Set-Cookie: sessionid=<token>; Path=/; HttpOnly`；失败则带错误信息重新返回登录页。
3. **会话校验**：后续请求在 `HandleRecv` 中从 `Cookie` 头取出 `sessionid` 放入 `Response::sessionToken`。文件列表与网页 `multipart` 上传都会调用 `validateSession` 校验；未登录访问文件列表或提交网页上传时重定向到登录页。
4. **注销**：`GET /logout` 调用 `destroySession` 删除服务端会话，并返回 `302 Location: /login` 与清除 Cookie 的 `Set-Cookie`。

### 5.4 文件下载流程（含 Range 断点续传）

```mermaid
flowchart TD
    A["GET /download/文件名"] --> B{"resolveUnderRoot 路径合法？"}
    B -->|"否"| R["重置响应为 /redirect，302 回列表"]
    B -->|"是"| C{"打开文件成功？"}
    C -->|"否"| R
    C -->|"是"| D["fstat 读取总大小 total"]
    D --> E{"携带 Range 头？"}
    E -->|"否"| F["200 OK，从头发送整个文件"]
    E -->|"是"| G{"单区间且起点小于 total？"}
    G -->|"起点越界"| H["416 Range Not Satisfiable<br/>Content-Range: bytes */total"]
    G -->|"格式不认识或多区间"| F
    G -->|"是"| I["206 Partial Content<br/>Content-Range: bytes start-end/total"]
    I --> J["sendfile 按 offset 与 count 发送"]
    F --> J
```

1. **路径安全**：`resolveUnderRoot("filedir", filename, fullPath)` 逐段消解 `.` 与 `..`，任何跳出 `filedir` 的路径都会被拒绝并转为 `/redirect`。
2. **打开文件**：只读打开文件并 `fstat` 取总大小；失败同样重定向回列表。
3. **解析 Range**：`parseRange` 支持 `bytes=start-end`、`bytes=start-`、`bytes=-suffix` 三种单区间写法；起点越界返回 `416` 并附带 `Content-Range: bytes */total`；多区间或无法识别的格式按整份处理。
4. **构造响应头**：整份返回 `200 OK`，区间返回 `206 Partial Content`；统一带 `Content-Type`（`mimeTypeOf` 按扩展名推导）、`Content-Length`、`Accept-Ranges: bytes`、`Connection: keep-alive`，区间响应额外带 `Content-Range`。
5. **发送文件**：`bodyType = FILE_TYPE`，`HandleSend` 按 `sendOffset` 与 `sendCount` 使用 `sendfile` 发送文件内容；遇到 `EAGAIN` 保留已发送进度并在下次可写事件继续。

### 5.5 文件上传流程

**（1）网页表单上传（`multipart/form-data`，需登录）**

1. `POST /upload` 且 `Content-Type` 为 `multipart/form-data` 时先校验会话 Cookie，未登录直接重定向；已登录则进入上传状态机。
2. `FILE_BEGIN_FLAG`：校验首行等于 `--<boundary>`，不匹配则重定向回文件列表。
3. `FILE_HEAD`：逐行读取分片头直到空行，提取 `filename`；随后校验文件名为 `filedir` 下合法单层文件名（不含 `/`、`\`、`..`），以截断方式创建文件，进入 `FILE_CONTENT`。
4. `FILE_CONTENT`：每个接收批次以追加二进制方式写入，并在缓冲区中查找结束边界 `\r\n--<boundary>--\r\n`；边界跨包时保留尾部数据等待下次 `recv`；命中后进入 `FILE_COMPLATE`，响应 `/redirect`，由 `HandleSend` 返回 302 刷新列表。

**（2）分片续传上传（`/upload/status`、`POST /upload`、`/upload/abort`）**

```mermaid
flowchart TD
    A["writeChunk 收到分片<br/>hash / name / total / start / data / len / md5"] --> B{"参数校验：hash、文件名、偏移、长度与 md5 格式"}
    B -->|"不合法"| X1["返回失败与错误原因"]
    B -->|"合法"| C{"已存在 .meta 且总大小一致？"}
    C -->|"不一致"| X1
    C -->|"无记录"| D["首次写入：临时文件写 .meta 后 rename"]
    C -->|"一致"| E
    D --> E["pwrite 按偏移写入 .part，fsync 后关闭"]
    E --> F["读取 .ranges，合并新区间并原子写回"]
    F --> G{"区间恰好覆盖 0 至 total-1？"}
    G -->|"否"| H["返回成功，finished=false"]
    G -->|"是"| I{"校验 .part 大小等于 total？"}
    I -->|"否"| X2["拒绝合并并返回失败"]
    I -->|"是"| M{"带了 md5 参数？"}
    M -->|"是"| N{"全文件 MD5 一致？"}
    N -->|"否"| X3["清理三件套并返回失败"]
    N -->|"是"| J
    M -->|"否"| J["重命名到 filedir/，删除 .meta 与 .ranges"]
    J --> K["返回成功，finished=true"]
```

1. **查询进度**：`GET /upload/status?hash=xxx` 调用 `receivedRanges(hash)`，以 `text/plain` 返回如 `0-1048575,2097152-3145727` 的区间串，无记录返回空串。
2. **接收分片**：`POST /upload?hash=&name=&total=&start=[&md5=]`（`Content-Type` 非 `multipart/form-data`，正文为原始字节）。`processResumableUpload` 要求存在 `Content-Length` 且请求体收全后才调用 `UploadManager::writeChunk`，避免把半片数据写入文件。`md5` 为可选参数，给出时须为 32 位十六进制串，作为全文件摘要用于合并前校验。
3. **写入与校验**：校验 `hash` 非空且不超过 64 字符、文件名经 `safeBaseName` 只保留最后一段、`total > 0`、`start >= 0`、`len > 0` 且不越界；`.meta` 已存在时总大小必须一致；`pwrite` 写入后 `fsync`，再合并区间并以临时文件 + `rename` 更新 `.ranges`。
4. **合并与清理**：仅当区间恰好覆盖 `[0, total-1]` 且 `.part` 实际大小等于 `total` 时，先按需校验全文件 MD5（`utils/md5.h` 流式计算 `.part` 摘要；不一致则删除三件套并返回 `ERR 全文件 MD5 校验不一致，已清理服务端分片`），通过后再把 `.part` 重命名到上一级目录 `filedir/<文件名>` 并删除 `.meta`、`.ranges`；否则保持可续传状态。
5. **响应结果**：结果写入 `/upload_result`，由 `HandleSend` 以 `text/plain` 返回 `OK 分片已接收`、`OK 上传完成` 或 `ERR <原因>`。
6. **取消与过期清理**：`POST /upload/abort?hash=xxx`（或 `DELETE`）删除该 hash 的三件套并返回 `OK`；`GET /upload/abort` 返回 `405` 并附 `Allow: POST, DELETE`。服务启动时清理超过 24 小时的未完成上传，运行期间每 60 次心跳（约 1 分钟）清理超过 1 小时未更新的残片。
7. **方法语义**：`/delete` 与 `/upload/abort` 会改变服务端状态，只接受 `POST` 或 `DELETE`（无请求体），`GET` 调用返回 `405 Method Not Allowed`；网页列表的删除按钮改为 POST 表单，网页取消上传与 Qt 客户端均以 POST 调用。

### 5.6 空闲连接回收与定时器流程

1. **心跳**：`main` 中 `alarm(1)` 每秒发送一次 `SIGALRM`；信号处理函数只做两件事：向 `eventHandlerPipe[1]` 写入信号值、再次 `alarm(1)` 续期（不在信号处理中调用非异步信号安全函数）。
2. **统一事件源**：管道读端可读时主线程投递 `HandleSig` 任务；`HandleSig::process()` 循环读空管道，遇到 `SIGALRM` 则调用 `TimerList::tick()`。
3. **到期关闭**：每个新连接以 `idleTimeout` 加入定时器；收到数据时 `touchConnTimer(fd)` 调用 `adjust` 顺延到期时间；`tick()` 触发到期回调，经 `EventBase::closeConnection(g_epollFd, fd)` 移除定时器、清理状态表、从 `epoll` 摘除并关闭套接字。
4. **周期清理**：`HandleSig` 每累计 60 次 `SIGALRM` 调用一次 `UploadManager::cleanupStale(3600)`，删除长时间未更新的上传临时文件。
5. **重新武装**：`HandleSig` 末尾调用 `modifyWaitFd` 为管道读端重置 `EPOLLONESHOT`，等待下一次信号。

## 6. HTTP 接口一览

| 方法与路径 | 说明 | 主要响应 |
| --- | --- | --- |
| `GET /`、`GET /filelist` | 文件列表页（需登录） | `200` HTML；未登录 `302` 到 `/login` |
| `GET /login`、`GET /register` | 登录 / 注册页面 | `200` HTML 模板 |
| `POST /login` | 表单字段 `username`、`password` | 成功 `302` 到 `/` 并 `Set-Cookie: sessionid=...; Path=/; HttpOnly`；失败 `200` 页面显示错误 |
| `POST /register` | 表单字段 `username`、`password`、`password2` | 成功 `302` 到 `/login`；失败 `200` 页面显示错误 |
| `GET /logout` | 注销当前会话 | `302` 到 `/login` 并清除 Cookie |
| `GET /download/<文件名>`（需登录） | 下载文件，可带 `Range` 头 | `200` 整份；`206` 区间 + `Content-Range`；起点越界 `416` + `Content-Range: bytes */total`；未登录 `302` 到 `/login` |
| `POST /delete/<文件名>`（或 `DELETE`，需登录） | 删除 `filedir` 下文件；`GET` 返回 `405`；未登录跳登录页 | `302` 到 `/` 或 `/login`；`405` + `Allow: POST, DELETE` |
| `POST /upload`（`multipart/form-data`） | 网页上传（需登录） | `302` 到 `/` |
| `GET /upload/status?hash=`（需登录） | 查询已接收区间 | `200 text/plain`，区间串或空串；未登录 `401` |
| `POST /upload?hash=&name=&total=&start=[&md5=]`（需登录） | 上传一个分片（正文为原始字节）；`md5` 可选，合并前做全文件校验 | `200 text/plain`：`OK 分片已接收` / `OK 上传完成` / `ERR 原因`（未登录返回 `ERR 未登录，请先登录后再上传`） |
| `POST /upload/abort?hash=`（或 `DELETE`，需登录） | 放弃上传并清理断点；`GET` 返回 `405`；未登录返回 `401` | `200 text/plain`：`OK`；`405` + `Allow: POST, DELETE`；`401 text/plain`：`未登录` |
| 其他 | — | `302` 到 `/` |

## 7. 项目特点

- **零第三方网络库**：`epoll`、`socket`、`sendfile`、`pthread` 等系统调用直接使用，仅依赖 SQLite3 存储用户。
- **Reactor + 线程池**：主线程专职事件等待与分发；连接以 `EPOLLET` + `EPOLLONESHOT` 注册，配合非阻塞读写与重新注册，保证同一连接同一时刻只被一个工作线程处理。
- **统一事件源**：`SIGALRM` 经 `socketpair` 转为 `epoll` 可读事件，定时器与空闲连接回收全部在事件循环体系内完成，信号处理函数保持异步信号安全。
- **状态表线程安全**：`FdStatusMap<T>` 在容器操作层加锁，配合每连接独立状态，避免了并发访问 `unordered_map` 触发重哈希导致的崩溃，同时不再需要全局粗粒度锁。
- **流式 HTTP 处理**：请求按行、按阶段增量解析，上传边接收边落盘；`multipart` 与断点续传分片均不依赖整包缓存。
- **完整的文件服务能力**：会话登录、带权限校验的文件列表与网页上传、`Range` 下载（`206` / `416`）、按扩展名生成 `Content-Type`、`sendfile` 零拷贝发送。
- **可靠的续传落盘**：`.meta`、`.ranges` 采用“临时文件 + `rename`”原子更新，分片 `fsync` 后才记录进度；仅当区间完整覆盖且文件大小一致才合并，避免半截文件冒充成品。
- **防御式细节**：`resolveUnderRoot` 拦截目录穿越，上传文件名单独校验，模板缺失时回退最小页面并补齐占位符替换，连接关闭统一走 `closeConnection` 防止 fd / 定时器泄漏，日志自动建目录并滚动。

## 8. 构建与运行

### 8.1 环境要求

- 操作系统：Linux（依赖 `<sys/epoll.h>`、`sendfile`、`pthread`，Windows 无法直接编译运行）
- 编译工具：`g++`（`makefile` 使用 `-std=c++11`）、`make`
- 依赖库：SQLite3 开发库（`sqlite3.h` 与 `-lsqlite3`，Debian / Ubuntu 可安装 `libsqlite3-dev`）

### 8.2 编译

```bash
make            # 生成可执行文件 main
make clean      # 清理目标文件与可执行文件
```

实际编译集合为 `main.cpp`、`fileserver/fileserver.cpp`、`threadpool/threadpool.cpp`、`event/myevent.cpp`、`utils/utils.cpp`、`log/log.cpp`、`timer/lst_timer.cpp`、`http/http_util.cpp`、`http/mime.cpp`、`db/user_auth.cpp`、`upload/upload_session.cpp`，链接 `-lpthread -lsqlite3`。

> `makefile` 中保留的 `client` / `clients` 目标指向已从仓库移除的终端客户端源码；图形客户端请见独立项目 **QtWbServerLinet**。

### 8.3 运行

在项目根目录执行（程序使用相对路径读取 `html/`，写入 `filedir/`、`db/users.db` 与 `logs/`）：

```bash
./main                         # 默认：端口 10086，线程数 4，空闲超时 60 秒，日志级别 info
./main -p 8080 -t 8 -i 120 -l debug
./main -h                      # 查看参数说明
```

启动后浏览器访问 `http://<服务器IP>:10086/`，未登录会跳转到登录页；首次使用先注册账号再登录。运行日志写入 `logs/` 目录（形如 `webserver.YYYYMMDD.log`），同时输出到控制台。

### 8.4 开发环境

- 编辑器：Visual Studio Code（`.vscode` 配置）或 Visual Studio（`.sln` / `.vcxproj` 仅登记部分文件，用于代码阅读）
- Windows 下开发建议使用 WSL2 或 Remote-SSH，在 Linux 侧编译调试
- 配套 Qt 客户端（HttpDownloadTester / QtWbServerLinet）使用 `/upload/status`、`POST /upload`、`POST /upload/abort` 协议与本服务端对接；服务端要求登录后才能下载/上传，客户端需先 `POST /login` 取得 `sessionid` 并在后续请求携带 `Cookie`

## 9. 已知边界与后续方向

| 方面 | 当前情况 | 后续方向 |
| --- | --- | --- |
| 接口鉴权 | 文件列表、下载、删除、网页上传、进度查询、分片上传、取消上传均校验 `sessionid` 会话；未登录下载/删除跳转 `/login`，API 返回 `401` 或 `ERR` | 目录与文件尚未按用户隔离，后续可在会话中加入用户维度并限制删除权限 |
| 会话管理 | 会话保存在进程内存的 `unordered_map` 中，无有效期与定期清理，服务重启即失效 | 增加会话过期时间与后台清理，必要时持久化到 SQLite |
| 口令安全 | 口令以随机盐 + FNV-1a 64 散列存储，仅满足“不存明文”，不具备密码学强度 | 替换为 SHA-256、bcrypt、Argon2 等方案 |
| 传输安全 | 仅支持明文 HTTP；`utils/io.h` 保留了读写与发送封装，便于替换 | 接入 TLS，实现 HTTPS |
| 数据库脚本 | 运行时使用 SQLite 自动建表；`db/schema.sql` 仍是早期 MySQL 表结构参考脚本 | 清理或替换为 SQLite 建表脚本 |
| 功能范围 | 仅支持单区间 `Range`，多区间按整份处理；无目录、重命名、在线预览等功能 | 按需扩展多区间、目录管理与前端能力 |
| 完整性校验 | 文件标识仍为 FNV-1a 首/中/尾抽样（断点会话键）；网页端、Qt 客户端与 CLI 都流式计算整文件 MD5 并随分片提交，服务端在合并 `.part` 前用 `utils/md5.h` 做全量校验，不一致时清理分片并拒绝落盘 | 可把 `md5` 设为协议必填项，或把文件标识升级为全文件摘要 |
