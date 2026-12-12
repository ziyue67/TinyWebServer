#include "myevent.h"
#include <mutex>
using namespace std;
// 全局状态锁：
// requestStatus / responseStatus 是四个工作线程共享的 unordered_map，
// 并发 insert/erase/lookup 会破坏哈希表内部指针（表现为随机 SIGSEGV）。
// 这里用粗粒度锁保证正确性，代价是多线程处理被串行化。
// 想要真正并发，需要改成"每连接一份状态对象"，而不是按 fd 索引全局表。
static std::mutex g_statusMutex;
// 定时器与 epoll 句柄：由 WebServer 在启动时通过 bind 系列函数注入
static TimerList *g_timerList = nullptr;
static int g_idleTimeout = 60;
static int g_epollFd = -1;

// 校验请求中的文件名：禁止空名、绝对路径、以及包含 .. 的相对路径，
// 否则 /download/../xxx 或 /delete/../xxx 会穿越到项目目录之外（任意文件读取/删除）
static bool isSafeFileName(const string &name)
{
    if (name.empty())
    {
        return false;
    }
    if (name[0] == '/')
    {
        return false;
    }
    if (name.find("..") != string::npos)
    {
        return false;
    }
    return true;
}

// 请求状态映射表，键(文件描述符)，值（对应的Request对象）
// 类静态成员的定义（不能加 static，否则会变成文件内私有的独立变量）
unordered_map<int, Request> EventBase::requestStatus;
// 响应状态映射表。键（文件描述符），值（对应的Response对象）
// 类静态成员的定义
unordered_map<int, Response> EventBase::responseStatus;

// 处理新连接事件
/*
1：接受客户端连接
2：设置连接为非阻塞模式
3：将新连接添加到epoll监听
*/

void AcceptConn::process()
{
    // 监听套接字使用边缘触发（EPOLLET），必须循环 accept 直到 EAGAIN。
    // 只 accept 一次的话，一次事件只取走一个连接，其余连接滞留在内核队列里，
    // 队列满后新连接会被直接丢弃（高并发下大量请求失败）
    while (true)
    {
        // 初始化客户端地址结构长度
        clientAddrLen = sizeof(clientAddr);
        // 接受新连接
        int accFd = accept(m_listenFd, (sockaddr *)&clientAddr, &clientAddrLen);
        if (accFd == -1)
        {
            // 队列已清空，这是 ET 模式下的正常退出条件
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                break;
            }
            // 被信号打断，继续取连接
            if (errno == EINTR)
            {
                continue;
            }
            cout << outHead("error") << "接受新连接失败 (errno=" << errno << ")" << endl;
            break;
        }
        // 设置新连接为非阻塞模式
        setNonBlocking(accFd);
        // 文件描述符会被内核复用，先清掉上一个连接残留的状态，避免新旧请求串台
        {
            std::lock_guard<std::mutex> statusLock(g_statusMutex);
            requestStatus.erase(accFd);
            responseStatus.erase(accFd);
        }
        // 将新连接添加到epoll监听
        addWaitFd(m_epollFd, accFd, true, true);
        cout << outHead("info") << "接受新连接" << accFd << " 成功" << endl;
    }
}
// 处理接收数据事件
/*
1：接收客户端数据
2：解析HTTP请求
3：根据请求类型构建响应
*/
void HandleRecv::process()
{
    // 保护全局 requestStatus / responseStatus：多线程并发访问会导致哈希表损坏
    std::lock_guard<std::mutex> statusLock(g_statusMutex);
    // 记录开始处理事件的日志
    cout << outHead("info") << "开始处理客户端" << m_clientFd << " 的一个 HandleRecv 事件" << endl;

    // 初始化请求状态
    // 如果该文件描述符没有对应的Request对象，会自动创建一个新的
    requestStatus[m_clientFd];
    // 读取输入，检测是否是断开连接，否则处理请求
    char buf[2048];  // 数据接收缓冲区
    int recvLen = 0; // 实际接收到的数据长度
    while (1)
    {
        // 循环接收数据，直到缓冲区读取不到数据，或者请求消息处理完成时退出循环
        // 从客户端接收数据
        recvLen = recv(m_clientFd, buf, 2048, 0);
        // 处理接收结果
        // 对方关闭连接，直接断开连接，设置当前状态为HANDLE_ERROR，再退出循环
        if (recvLen == 0)
        {
            cout << outHead("info") << "客户端" << m_clientFd << " 关闭连接" << endl;
            requestStatus[m_clientFd].status = HANDLE_ERROR;
            break;
        }
        // 接收出错：非阻塞模式下 EAGAIN/EWOULDBLOCK 表示暂无数据，需要重新注册等待
        // 注意这里必须是比较，写成 if (recvLen = -1) 会把返回值覆盖成 -1 且恒为真
        if (recvLen < 0)
        {
            if (errno != EAGAIN)
            {
                requestStatus[m_clientFd].status = HANDLE_ERROR;
                cout << outHead("error") << "接受数据时返回 -1 (errno" << errno << ")" << endl;
                break;
            }
            // 假设缓冲区为空，表示需要等等数据发送，由于是EPOLLONESHOT，再退出循环，等再发来数据时再处理
            modifyWaitFd(m_epollFd, m_clientFd, true, true, false);
            break;
        }
        // 成功接收到数据
        requestStatus[m_clientFd].recvMsg.append(buf, recvLen);
        // 边接收数据边处理
        // 用于保存字符串查找结果的变量
        // 保存字符串查找结果，每次查找都可以用该变量暂时存储查询结果
        string::size_type endIndex = 0;
        // 状态1：处理HTTP请求行
        if (requestStatus[m_clientFd].status == HANDLE_INIT)
        {
            // 查找请求行结束标记 \r\n
            endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n");

            if (endIndex != string::npos)
            {
                // 保存请求行
                // 解析请求行并更新状态
                requestStatus[m_clientFd].setRequstLine(requestStatus[m_clientFd].recvMsg.substr(0, endIndex + 2));
                // 删除已处理的请求行数据
                requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2); // 删除收到的数据中的请求行
                // 更新状态为处理请求头
                requestStatus[m_clientFd].status = HANDLE_HEAD; // 将状态设置为处理消息首部
                cout << outHead("info") << "处理客户端" << m_clientFd << " 的请求行完成" << endl;
            }
        }
        // 状态2：处理HTTP请求头
        if (requestStatus[m_clientFd].status == HANDLE_HEAD)
        {
            string curLine; // 用于暂时存放获取的一行数据
            while (1)
            {
                // 查找头部行结束标记
                endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n");
                if (endIndex == string::npos)
                {
                    break;
                }
                // 提取并删除当前行
                curLine = requestStatus[m_clientFd].recvMsg.substr(0, endIndex + 2);
                requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2);
                if (curLine == "\r\n")
                {
                    // 空行表示头部结束
                    // 如果是空行，将状态修改为等待解析消息体
                    requestStatus[m_clientFd].status = HANDLE_BODY;
                    // 如果是multipart/form-data类型，初始化文件处理状态
                    if (requestStatus[m_clientFd].msgHeader["Content-Type"] == "multipart/form-data")
                    {
                        requestStatus[m_clientFd].fileMsgStatus = FILE_BEGIN_FLAG;
                    }
                    cout << outHead("info") << "处理客户端" << m_clientFd << " 的消息首部完成" << endl;
                    if (requestStatus[m_clientFd].requestMethod == "POST")
                    {
                        cout << outHead("info") << "客户端 " << m_clientFd << " 发送 POST 请求，开始处理请求体" << endl;
                    }
                    break; // 退出首部字段循环
                }
                // 解析并保存头部字段
                requestStatus[m_clientFd].addHeaderOpt(curLine);
            }
        }
        // 状态3：处理HTTP请求体
        // 如果是处理消息体的状态，根据请求类型执行特定的操作
        if (requestStatus[m_clientFd].status == HANDLE_BODY)
        {

            // GET请求处理
            if (requestStatus[m_clientFd].requestMethod == "GET")
            {
                responseStatus[m_clientFd].bodyFileName = requestStatus[m_clientFd].rquestResourse;

                // 添加写事件监听
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                requestStatus[m_clientFd].status = HADNLE_COMPLATE;
                std::cout << outHead("info") << "客户端 " << m_clientFd << " 发送 GET 请求，已将请求资源构成 Response 写事件等待发送数据" << std::endl;
                break;
            }

            // POST请求处理（文件上传）
            if (requestStatus[m_clientFd].requestMethod == "POST")
            {
                std::string::size_type beginSize = requestStatus[m_clientFd].recvMsg.size();

                // 文件上传处理逻辑
                if (requestStatus[m_clientFd].msgHeader["Content-Type"] == "multipart/form-data")
                { // 如果发送的是文件

                    // 文件上传状态1：处理开始边界
                    if (requestStatus[m_clientFd].fileMsgStatus == FILE_BEGIN_FLAG)
                    {
                        std::cout << outHead("info") << "客户端 " << m_clientFd << " 的 POST 请求用于上传文件，寻找文件头开始边界..." << std::endl;

                        // 查找边界行，查找\r\n
                        endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n");

                        // 当前状态下，\r\n 前的数据必须是文件信息开始的标志
                        if (endIndex != std::string::npos)
                        {
                            std::string flagStr = requestStatus[m_clientFd].recvMsg.substr(0, endIndex);

                            // 验证边界是否正确
                            if (flagStr == "--" + requestStatus[m_clientFd].msgHeader["boundary"])
                            { // 如果等于 "--" 加边界，进入下一个状态
                                // 进入文件头处理状态
                                requestStatus[m_clientFd].fileMsgStatus = FILE_HEAD; // 进入下一个状态
                                // 新一次上传，清空上次残留的文件名（该字段用 += 累积）
                                requestStatus[m_clientFd].recvFileName.clear();
                                // 删除已处理的边界行
                                requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2); // 将开始标志行删除（包括 /r/n）
                                std::cout << outHead("info") << "客户端 " << m_clientFd << " 的 POST 请求体中找到文件头开始边界，正在处理文件头..." << std::endl;
                            }
                            else
                            {
                                // 边界错误，返回重定向响应
                                // 如果和边界不同，表示出错，直接返回重定向报文，重新请求文件列表
                                responseStatus[m_clientFd].bodyFileName = "/redirect";
                                modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 重置可读事件和可写事件，用于发送重定向回复报文
                                requestStatus[m_clientFd].status = HADNLE_COMPLATE;
                                std::cout << outHead("error") << "客户端 " << m_clientFd << " 的 POST 请求体中没有找到文件头开始边界，添加重定向 Response 写事件，使客户端重定向到文件列表" << std::endl;
                                break;
                            }
                        }
                    }
                    // 文件传状态2：处理文件头
                    if (requestStatus[m_clientFd].fileMsgStatus == FILE_HEAD)
                    {
                        string strLine;
                        while (1)
                        {
                            // 查找 \r\n 表示一行数据
                            endIndex = requestStatus[m_clientFd].recvMsg.find("\r\n");
                            if (endIndex != string::npos)
                            {
                                // 提取当前行
                                strLine = requestStatus[m_clientFd].recvMsg.substr(0, endIndex + 2);
                                requestStatus[m_clientFd].recvMsg.erase(0, endIndex + 2);
                                // 空行表示文件头结束
                                // 检测是否为空行，如果是空行，修改状态，退出
                                if (strLine == "\r\n")
                                {
                                    requestStatus[m_clientFd].fileMsgStatus = FILE_CONTENT;
                                    // 同名文件应当覆盖而非追加：进入内容阶段时先截断建空文件，
                                    // 后面的分块写入继续用 app 模式（否则每块都会重新截断，只剩最后一块）
                                    if (!requestStatus[m_clientFd].recvFileName.empty())
                                    {
                                        ofstream truncFile("filedir/" + requestStatus[m_clientFd].recvFileName,
                                                           ios::out | ios::trunc | ios::binary);
                                    }
                                    cout << outHead("info") << "客户端" << m_clientFd << " 的 POST 请求体中文件头处理成功，正在接收并保存文件内容..." << endl;
                                    break;
                                }
                                // 查找filename字段
                                // 注意必须用赋值：写成 == 会让 endIndex 沿用上一行 "\r\n" 的位置，
                                // 使每一行都误判为包含 filename，erase 成空串后下面 operator[] 越界直接 abort
                                endIndex = strLine.find("filename");
                                if (endIndex != string::npos)
                                {
                                    // 提取文件名
                                    strLine.erase(0, endIndex + std::string("filename=\"").size()); // 将真正 filename 前的所有字符删除
                                    // 边界保护：strLine 可能已被截断为空串，strLine[i] 越界会触发断言
                                    for (size_t i = 0; i < strLine.size() && strLine[i] != '\"'; ++i)
                                    {
                                        // 保存文件名
                                        requestStatus[m_clientFd].recvFileName += strLine[i];
                                    }
                                    cout << outHead("info") << "客户端 " << m_clientFd << " 的 POST 请求体中找到文件名字 " << requestStatus[m_clientFd].recvFileName << " ，继续处理文件头..." << endl;
                                }
                            }
                            else
                            {
                                // 证明没有找到完整行，退出循环等等更多数据
                                break;
                            }
                        }
                    }
                    // 文件上传状态3：处理文件内容
                    if (requestStatus[m_clientFd].fileMsgStatus == FILE_CONTENT)
                    {
                        // 以二进制模式打开文件
                        ofstream ofs("filedir/" + requestStatus[m_clientFd].recvFileName, ios::out | ios::app | ios::binary);
                        if (!ofs)
                        {
                            cout << outHead("error") << "客户端 " << m_clientFd << " 的 POST 请求体所需要保存的文件打开失败，正在重新打开文件..." << endl;
                            break;
                        }
                        while (1)
                        {
                            // 计算剩余数据长度
                            int saveLen = requestStatus[m_clientFd].recvMsg.size();
                            if (saveLen == 0)
                            {
                                // 长度为空时退出循环，等等接收数据时再处理
                                break;
                            }
                            // 在剩余的字符当中搜索标志 \r
                            endIndex = requestStatus[m_clientFd].recvMsg.find('\r');
                            if (endIndex != std::string::npos)
                            { // 如果有 \r 后面有可能是文件结束标识
                                int boundarySecLen = requestStatus[m_clientFd].msgHeader["boundary"].size() + 8;
                                if (requestStatus[m_clientFd].recvMsg.size() - endIndex >= boundarySecLen)
                                {
                                    // 检查是否是结束边界
                                    // 判断后面这部分数据是否为结束边界"\r\n"
                                    if (requestStatus[m_clientFd].recvMsg.substr(endIndex, boundarySecLen) ==
                                        "\r\n--" + requestStatus[m_clientFd].msgHeader["boundary"] + "--\r\n")
                                    {
                                        if (endIndex == 0)
                                        { // 表示边界前的数据都已经写入文件，设置文件接收完成，进入下一个状态
                                            std::cout << outHead("info") << "客户端 " << m_clientFd << " 的 POST 请求体中的文件数据接收并保存完成" << std::endl;
                                            // 文件接收完成
                                            requestStatus[m_clientFd].fileMsgStatus = FILE_COMPLATE;
                                            break;
                                        }

                                        // 如果后面不是结束标识，先将 \r 之前的所有数据写入文件，在循环的下一轮会进到上一个if，结束整个处理
                                        saveLen = endIndex;
                                    }
                                    else
                                    {
                                        // 如果不是边界，在 \r 后再次搜索 \r，如果搜索到了，写入的数据截至到第二个 \r，否则将所有数据写入
                                        // 写入边界前的数据
                                        endIndex = requestStatus[m_clientFd].recvMsg.find('\r', endIndex + 1);
                                        if (endIndex != std::string::npos)
                                        {
                                            saveLen = endIndex;
                                        }
                                    }
                                }
                                else
                                {
                                    if (endIndex == 0)
                                    {
                                        break;
                                    }
                                    // 否则将endinex前的数据写入文件
                                    saveLen = endIndex;
                                }
                            }
                            ofs.write(requestStatus[m_clientFd].recvMsg.c_str(), saveLen);
                            requestStatus[m_clientFd].recvMsg.erase(0, saveLen);
                        }
                        ofs.close();
                    }
                    //
                    if (requestStatus[m_clientFd].fileMsgStatus == FILE_COMPLATE)
                    {
                        // 设置响应消息的资源路径，在 HandleSend 中根据请求资源构建整个响应消息并发送
                        responseStatus[m_clientFd].bodyFileName = "/redirect";
                        // 完成后重置可读事件和可写事件，用于发送重定向回复报文
                        modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                        requestStatus[m_clientFd].status = HADNLE_COMPLATE;
                        cout << outHead("info") << "客户端 " << m_clientFd << " 的 POST 请求体处理完成，添加 Response 写事件，发送重定向报文刷新文件列表" << endl;
                        break;
                    }
                }
                else
                {
                    // 非文件POST请求
                    responseStatus[m_clientFd].bodyFileName = "/redirect";
                    modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                    cout << outHead("error") << "客户端 " << m_clientFd << " 的 POST 请求中接收到不能处理的数据，添加 Response 写事件，返回重定向到文件列表的报文" << endl;
                    break;
                }
            }
        }
    }
    // 请求处理完成后的清理工作
    if (requestStatus[m_clientFd].status == HADNLE_COMPLATE)
    {
        // 如果请求处理完成，将该套接字对应的请求删除
        cout << outHead("info") << "客户端 " << m_clientFd << " 的请求消息处理成功" << endl;
        // 成功完成，删除请求状态
        requestStatus.erase(m_clientFd);
    }
    else if (requestStatus[m_clientFd].status == HANDLE_ERROR)
    {
        // 错误处理: 关闭连接并清理资源
        // 请求处理错误，关闭该文件描述符，将该套接字对应的请求删除，从监听列表中删除该文件描述符
        cout << outHead("error") << "客户端 " << m_clientFd << " 的请求消息处理失败，关闭连接" << endl;
        // 先删除监听的文件描述符
        deleteWaitFd(m_epollFd, m_clientFd);
        // 再关闭文件描述符
        shutdown(m_clientFd, SHUT_WR);
        close(m_clientFd);
        requestStatus.erase(m_clientFd);
    }
};
// 处理发送数据事件
// 1.构建HTTP响应 2.发送响应数据 3.处理发送失败情况
void HandleSend::process()
{
    // 保护全局 responseStatus：多线程并发访问会导致哈希表损坏
    std::lock_guard<std::mutex> statusLock(g_statusMutex);
    cout << outHead("info") << "开始处理客户端 " << m_clientFd << " 的一个 HandleSend 事件" << endl;
    // 检查是否有等待处理的响应
    if (responseStatus.find(m_clientFd) == responseStatus.end())
    {
        cout << outHead("info") << "客户端 " << m_clientFd << " 没有要处理的响应消息" << endl;
        return;
    }
    // 状态1：初始化响应
    if (responseStatus[m_clientFd].status == HANDLE_INIT)
    {
        // 防御：连接关闭后 fd 可能被内核立即复用，新连接在 accept 时重置了状态，
        // 而旧的发送任务仍在执行，此时 bodyFileName 为空，下面的 substr(1, ...) 会抛 out_of_range
        if (responseStatus[m_clientFd].bodyFileName.empty())
        {
            return;
        }
        // 解析请求类型和文件名
        string opera, filename;
        if (responseStatus[m_clientFd].bodyFileName == "/")
        {
            // 根目录请求
            opera = "/";
        }
        else
        {
            // 如果不是访问根目录，根据/对URL中路径 进行分隔，找到要执行的操作和操作文件
            int i = 1;
            while (i < responseStatus[m_clientFd].bodyFileName.size() && responseStatus[m_clientFd].bodyFileName[i] != '/')
            {
                ++i;
            }
            // 检查是否包含操作和对应的文件名，如果不满足 操作+文件名的格式，设置为重定向操作，将页面重定向到文件列表页面
            if (i < responseStatus[m_clientFd].bodyFileName.size() - 1)
            {
                opera = responseStatus[m_clientFd].bodyFileName.substr(1, i - 1);
                filename = responseStatus[m_clientFd].bodyFileName.substr(i + 1);
            }
            else
            {
                opera = "redirect";
            }
        }
        // 根据请求类型构造响应
        // 文件列表请求
        if (opera == "/")
        {
            // 如果是根目录，返回文件夹中所有文件名字
            // 添加状态行（构建状态行）
            responseStatus[m_clientFd].beforeBodyMsg = getStatusLine("HTTP/1.1", "200", "OK");
            // 生成文件列表HTML
            getFileLIstPage(responseStatus[m_clientFd].msgBody);
            // 构建消息头
            responseStatus[m_clientFd].msgBodyLen = responseStatus[m_clientFd].msgBody.size();
            // 根据消息体的数据长度添加头部信息
            responseStatus[m_clientFd].beforeBodyMsg += getMessHeader(to_string(responseStatus[m_clientFd].msgBodyLen), "html");
            // 加入一个空行
            responseStatus[m_clientFd].beforeBodyMsg += "\r\n";
            // 发送阶段用的是 beforeBodyMsgLen（状态行+首部的字节数），必须在这里赋值；
            // msgBodyLen 要保留为 HTML 正文长度，不能覆盖成首部长度
            responseStatus[m_clientFd].beforeBodyMsgLen = responseStatus[m_clientFd].beforeBodyMsg.size();
            // 设置标识、转换到发送数据的状态
            responseStatus[m_clientFd].bodyType = HTML_TYPE;
            responseStatus[m_clientFd].status = HANDLE_HEAD;
            responseStatus[m_clientFd].curStatusHasSenLen = 0;
            cout << outHead("info") << "客户端 " << m_clientFd << " 的响应消息用来返回文件列表页面，状态行和消息体已构建完成" << endl;
        }
        else if (opera == "download")
        {
            // 文件下载请求
            // 先校验文件名，防止 ../ 路径穿越读取项目外的任意文件
            if (!isSafeFileName(filename))
            {
                cout << outHead("error") << "客户端 " << m_clientFd << " 的下载请求包含非法文件名，重定向到文件列表" << endl;
                responseStatus[m_clientFd] = Response(); // 重置Response
                responseStatus[m_clientFd].bodyFileName = "/redirect";
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                return;
            }
            // 构建状态行
            responseStatus[m_clientFd].beforeBodyMsg = getStatusLine("HTTP/1.1", "200", "OK");
            responseStatus[m_clientFd].fileMsgFd = open(("filedir/" + filename).c_str(), O_RDONLY);
            if (responseStatus[m_clientFd].fileMsgFd == -1)
            {
                // 文件打开失败，返回重定向
                cout << outHead("error") << "客户端 " << m_clientFd << " 的请求消息要下载文件 " << filename << " ，但是文件打开失败，退出当前函数，重新进入用于返回重定向报文，重定向到文件列表" << endl;
                responseStatus[m_clientFd] = Response(); // 重置Response
                responseStatus[m_clientFd].bodyFileName = "/redirect";
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true); // 重置写事件
            }
            else
            {
                // 获取文件信息
                struct stat fileStat;
                fstat(responseStatus[m_clientFd].fileMsgFd, &fileStat);
                // 获取文件长度，作为消息体长度
                responseStatus[m_clientFd].msgBodyLen = fileStat.st_size;
                // 根据消息体构建消息首部（第3参是重定向地址，第4参才是 Content-Range，别传错位置）
                responseStatus[m_clientFd].beforeBodyMsg += getMessHeader(std::to_string(responseStatus[m_clientFd].msgBodyLen), "file", "", to_string(responseStatus[m_clientFd].msgBodyLen - 1));
                // 加入一个空行
                responseStatus[m_clientFd].beforeBodyMsg += "\r\n";
                responseStatus[m_clientFd].beforeBodyMsgLen = responseStatus[m_clientFd].beforeBodyMsg.size();
                // 设置标识，转换到发送数据的状态
                responseStatus[m_clientFd].bodyType = FILE_TYPE;   // 设置消息体的类型
                responseStatus[m_clientFd].status = HANDLE_HEAD;   // 设置状态为处理消息头
                responseStatus[m_clientFd].curStatusHasSenLen = 0; // 设置当前已发送的数据长度为0
                cout << outHead("info") << "客户端 " << m_clientFd << " 的请求消息要下载文件 " << filename << " ，文件打开成功，根据文件构建响应消息状态行和头部信息成功" << endl;
            }
        }
        else if (opera == "delete")
        {
            // 先校验文件名，防止 ../ 路径穿越删除项目外的任意文件
            if (!isSafeFileName(filename))
            {
                cout << outHead("error") << "客户端 " << m_clientFd << " 的删除请求包含非法文件名，已拒绝" << endl;
                responseStatus[m_clientFd] = Response();               // 重置Response
                responseStatus[m_clientFd].bodyFileName = "/redirect"; // 重定向回文件列表
                modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
                return;
            }
            // 在本地删除文件
            int ret = remove(("filedir/" + filename).c_str());
            if (ret != 0)
            {
                cout << outHead("error") << "客户端 " << m_clientFd << " 的请求消息要删除文件 " << filename << " 但是文件删除失败" << endl;
            }
            else
            {
                cout << outHead("info") << "客户端 " << m_clientFd << " 的请求消息要删除文件 " << filename << " 且文件删除成功" << endl;
            }
            // 不管文件删除是否成功，都要重定向到文件列表页面
            responseStatus[m_clientFd] = Response();               // 重置Response
            responseStatus[m_clientFd].bodyFileName = "/redirect"; // 设置为重定向报文
            cout << outHead("info") << "客户端 " << m_clientFd << " 的请求消息处理完成，发送重定向报文" << endl;
            // 重置EPOLLONESHOT，之后直接退出函数，使得可以再次进入函数重新构建文件列表的响应消息
            modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
            return;
        }
        else
        {
            // 其他请求(重定向)
            // 添加状态行
            responseStatus[m_clientFd].beforeBodyMsg = getStatusLine("HTTP/1.1", "302", "Moved Temporarily");
            // 构建重定向的消息首部
            responseStatus[m_clientFd].beforeBodyMsg += getMessHeader("0", "html", "/", "");
            // 加入一个空行
            responseStatus[m_clientFd].beforeBodyMsg += "\r\n";
            responseStatus[m_clientFd].beforeBodyMsgLen = responseStatus[m_clientFd].beforeBodyMsg.size();
            // 重定向报文没有消息体，走 EMPTY_TYPE 分支即可完成发送
            responseStatus[m_clientFd].bodyType = EMPTY_TYPE;  // 设置消息体的类型
            responseStatus[m_clientFd].status = HANDLE_HEAD;   // 缺少这行会让 status 停在 HANDLE_INIT，while(1) 变成死循环
            responseStatus[m_clientFd].curStatusHasSenLen = 0; // 设置当前已发送的数据长度为0
            cout << outHead("info") << "客户端 " << m_clientFd << " 的响应报文是重定向报文，状态行和消息首部已构建完成" << endl;
        }
    }
    while (1)
    {
        long long sentLen = 0;
        // 注意：必须是比较，否则每次进入都会把状态强制改回 HANDLE_HEAD，头部会被重复发送
        if (responseStatus[m_clientFd].status == HANDLE_HEAD)
        {
            // 开始发送消息体之前的所有数据
            sentLen = responseStatus[m_clientFd].curStatusHasSenLen;
            sentLen = send(m_clientFd, responseStatus[m_clientFd].beforeBodyMsg.c_str() + sentLen, responseStatus[m_clientFd].beforeBodyMsgLen - sentLen, 0);
            // 处理发送结果
            if (sentLen == -1)
            {
                if (errno != EAGAIN)
                {
                    // 非EAGAIN错误表示发送失败
                    // 如果不是缓冲区满，设置发送失败状态，并退出循环
                    responseStatus[m_clientFd].status = HANDLE_ERROR;
                    cout << outHead("error") << "发送响应体和消息首部时返回 -1 (errno = " << errno << ")" << endl;
                    break;
                }
                // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发
                break; // EAGAIN错误等待下次继续发送
            }
            // 更新已发送数据长度
            responseStatus[m_clientFd].curStatusHasSenLen += sentLen;
            // 如果数据已经发送完成，将状态设置为发送消息体
            if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].beforeBodyMsgLen)
            {
                responseStatus[m_clientFd].status = HANDLE_BODY;   // 设置为正在处理消息体的状态
                responseStatus[m_clientFd].curStatusHasSenLen = 0; // 设置已经发送的数据长度为 0
                cout << outHead("info") << "客户端 " << m_clientFd << " 响应消息的状态行和消息首部发送完成，正在发送消息体..." << endl;

                // 如果发送的是文件，输出提示信息
                if (responseStatus[m_clientFd].bodyType == FILE_TYPE)
                {
                    cout << outHead("info") << "客户端 " << m_clientFd << " 请求的是文件，开始发送文件 " << responseStatus[m_clientFd].bodyFileName << " ..." << endl;
                }
            }
        }
        // 检查是否发送完成
        if (responseStatus[m_clientFd].status == HANDLE_BODY)
        {
            // 根据是否发送完成
            if (responseStatus[m_clientFd].bodyType == HTML_TYPE)
            {
                // 消息体为 HTML 页面时的发送方法
                sentLen = responseStatus[m_clientFd].curStatusHasSenLen;
                sentLen = send(m_clientFd, responseStatus[m_clientFd].msgBody.c_str() + sentLen, responseStatus[m_clientFd].msgBodyLen - sentLen, 0);
                if (sentLen == -1)
                {
                    if (errno != EAGAIN)
                    {
                        // 如果不是缓冲区满，设置发送失败状态，并退出循环
                        responseStatus[m_clientFd].status = HANDLE_ERROR;
                        cout << outHead("error") << "发送 HTML 消息体时返回 -1 (errno = " << errno << ")" << endl;
                        break;
                    }
                    // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发送
                    break;
                }
                responseStatus[m_clientFd].curStatusHasSenLen += sentLen;

                // 如果数据已经发送完成，将状态设置为发送消息体
                if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].msgBodyLen)
                {
                    responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为正在处理消息体的状态
                    responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0
                    std::cout << outHead("info") << "客户端 " << m_clientFd << " 请求的是 HTML 文件，文件发送成功" << std::endl;
                    break;
                }
            }
            else if (responseStatus[m_clientFd].bodyType == FILE_TYPE)
            {
                // 注意：sendfile 的返回值必须保留，不能先被 curStatusHasSenLen 覆盖，
                // 否则错误检测失效且已发送长度永远不推进（会无限重发）
                off_t sendOffset = static_cast<off_t>(responseStatus[m_clientFd].curStatusHasSenLen);
                ssize_t sendRet = sendfile(m_clientFd, responseStatus[m_clientFd].fileMsgFd, &sendOffset,
                                           responseStatus[m_clientFd].msgBodyLen - responseStatus[m_clientFd].curStatusHasSenLen);
                if (sendRet == -1)
                {
                    if (errno != EAGAIN)
                    {
                        // 如果不是缓冲区满，设置发送失败状态
                        responseStatus[m_clientFd].status = HANDLE_ERROR;
                        cout << outHead("error") << "发送文件时返回 -1 (errno = " << errno << ")" << endl;
                        break;
                    }
                    // 如果缓冲区已满，退出循环，下面会重置 EPOLLOUT 事件，等待下次进入函数继续发送
                    break;
                }
                // 累加已经发送的数据长度
                responseStatus[m_clientFd].curStatusHasSenLen += static_cast<unsigned long>(sendRet);
                // 文件发送完成之后，重置 Response 为访问根目录的响应，向客户端传递文件列表
                if (responseStatus[m_clientFd].curStatusHasSenLen >= responseStatus[m_clientFd].msgBodyLen)
                {
                    responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为事件处理完成
                    responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0

                    std::cout << outHead("info") << "客户端 " << m_clientFd << " 请求的文件发送完成" << std::endl;
                    break;
                }
            }
            else if (responseStatus[m_clientFd].bodyType == EMPTY_TYPE)
            {
                // 空响应体
                // 消息体为空时直接进入下个状态，目前用于重定向报文的消息体发送
                responseStatus[m_clientFd].status = HADNLE_COMPLATE; // 设置为事件处理完成
                responseStatus[m_clientFd].curStatusHasSenLen = 0;   // 设置已经发送的数据长度为 0
                std::cout << outHead("info") << "客户端 " << m_clientFd << " 的重定向报文发送成功" << std::endl;
                break;
            }
        }
        // 错误处理
        if (responseStatus[m_clientFd].status == HANDLE_ERROR)
        {
            // 如果是出错状态，退出 while 处理
            break;
        }
        // 兜底：状态既不是 HEAD / BODY，也不是 ERROR（典型场景：连接关闭后 fd 被内核复用，
        // 新连接在 accept 时 erase 了状态，而旧的发送任务仍在跑，读到的是全新的 HANDLE_INIT 对象）。
        // 不在这里退出的话，while(1) 会三选一全不命中，纯空转把 CPU 打满。
        if (responseStatus[m_clientFd].status == HANDLE_INIT ||
            responseStatus[m_clientFd].status == HADNLE_COMPLATE)
        {
            break;
        }
    }
    // 发送完毕之后的清理工作
    if (responseStatus[m_clientFd].status == HADNLE_COMPLATE)
    {
        // 成功完成，删除响应状态
        responseStatus.erase(m_clientFd);
        modifyWaitFd(m_epollFd, m_clientFd, true, true, false); // 不再监听写事件
        cout << outHead("info") << "客户端 " << m_clientFd << " 的响应报文发送成功" << endl;
    }
    else if (responseStatus[m_clientFd].status == HANDLE_ERROR)
    {
        // 错误处理: 关闭连接并清理资源
        responseStatus.erase(m_clientFd);
        modifyWaitFd(m_epollFd, m_clientFd, true, true, false);
        // 关闭文件描述符
        shutdown(m_epollFd, SHUT_WR);
        close(m_clientFd);
        cout << outHead("error") << "客户端 " << m_clientFd << " 的响应报文发送失败，关闭相关的文件描述符" << endl;
    }
    else
    {
        // 如果不是完成了数据传输或出错，应该重置 EPOLLSHOT 事件，保证写事件可以继续产生，继续传输数据
        modifyWaitFd(m_epollFd, m_clientFd, true, true, true);
        // 退出函数，当执行失败时或数据传输完成时才需要关闭文件
        return;
    }
    if (responseStatus[m_clientFd].bodyType == FILE_TYPE)
    {
        close(responseStatus[m_clientFd].fileMsgFd);
    }
}
/**
 *@brief 构建HTTP状态行
 *@return 状态行字符串
 */
string HandleSend::getStatusLine(const std::string &httpVersion, const std::string &statusCode, const std::string &statusDes)
{
    string statusLine;
    // 记录状态行相关的参数
    responseStatus[m_clientFd].responseHttpVersion = httpVersion;
    responseStatus[m_clientFd].responseStatusCode = statusCode;
    responseStatus[m_clientFd].responseStatusDes = statusDes;
    // 构建状态行
    statusLine = httpVersion + " ";
    statusLine += statusCode + " ";
    statusLine += statusDes + "\r\n";
    return statusLine;
}

/**
 *@brief 构建文件列表HTML页面
 *@param fileListHtml    输出参数，存储生成的HTML
 */
void HandleSend::getFileLIstPage(string &fileListHtml)
{
    // 获取文件列表
    vector<string> fileVec;
    getFileVec("filedir", fileVec);
    // 读取HTML模板文件（构建页面）
    ifstream fileListStream("html/filelist.html", ios::in);
    string tempLine;
    // 复制模板文件开始部分（首先读取文件列表的 <!--filelist_label--> 注释前的语句）
    while (1)
    {
        getline(fileListStream, tempLine);
        if (tempLine == "<!--filelist_label-->")
        {
            break;
        }
        fileListHtml += tempLine + "\n";
    }
    // 插入文件列表内容
    for (const auto &filename : fileVec)
    {
        fileListHtml += "            <tr><td class=\"col1\">" + filename +
                        "</td> <td class=\"col2\"><a href=\"download/" + filename +
                        "\">下载</a></td> <td class=\"col3\"><a href=\"delete/" + filename +
                        "\" onclick=\"return confirmDelete();\">删除</a></td></tr>" + "\n";
    }
    // 将文件列表注释后的语句加入后面
    while (getline(fileListStream, tempLine))
    {
        fileListHtml += tempLine + "\n";
    }
}
/**
 *@brief 获取目录中的文件列表
 *@param dirName 目录路径
 *@param resVec 输出参数，存储文件列表
 */
void HandleSend::getFileVec(const string dirName, vector<string> &resVec)
{
    // 打开目录
    DIR *dir;
    dir = opendir(dirName.c_str());
    struct dirent *stdinfo;
    // 遍历目录项
    while (1)
    {
        // 获取文件夹中的一个文件
        stdinfo = readdir(dir);
        if (stdinfo == nullptr)
        {
            break;
        }
        resVec.push_back(stdinfo->d_name);
        if (resVec.back() == "." || resVec.back() == "..")
        {
            resVec.pop_back();
        }
    }
}
/**
 * @brief 构建HTTP消息头
 * @param contentLength 消息体长度
 * @param contentType 消息体类型
 * @param redirectLoction 重写向位置（可选）
 * @param contentRange 内容范围（可选）
 * @param 格式化之后的消息头字符串
 */
string HandleSend::getMessHeader(const string contentLenght, const string contentType, const string redirectLocation, const string contentRange)
{
    string headerOpt;
    // 添加消息体长度字段
    if (contentLenght != "")
    {
        headerOpt += "Content-Length: " + contentLenght + "\r\n";
    }
    if (contentType != "")
    {

        // 注意：这里判断的是 contentType，不是 contentLenght（原来两个分支写反了）
        if (contentType == "html")
        {
            headerOpt += "Content-Type: text/html;charset=UTF-8\r\n"; // 发送网页时指定的类型
        }
        else if (contentType == "file")
        {
            headerOpt += "Content-Type: application/octet-stream\r\n"; // 发送文件时指定的类型
        }
    }
    // 添加重定向位置字段
    if (redirectLocation != "")
    {
        headerOpt += "Location: " + redirectLocation + "\r\n";
    }
    // 添加文件范围的字段
    if (contentRange != "")
    {
        headerOpt += "Content-Range: " + contentRange + "\r\n";     
    }
    headerOpt += "Connection: keep-alive\r\n";
    return headerOpt;
}
// ==================================================================
// 定时器注入 + 统一关闭 + 信号处理
// ==================================================================