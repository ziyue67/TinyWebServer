#ifndef MESSAGE_H
#define MESSAGE_H

#include <iostream>
#include <string>
#include <sstream>
#include <map>
#include <unordered_map>

using namespace std;
// 定义Request或Response中数据的处理状态
// 定义消息处理状态的枚举
// 作用：用于跟踪请求或响应消息的处理进度
enum MSGSTATUS
{
    HANDLE_INIT,     // 初始状态，正在接收/发送头部数据（请求行或状态行+头部）
    HANDLE_HEAD,     // 正在接收/发送消息首部
    HANDLE_BODY,     // 正在接收/发送消息体
    HADNLE_COMPLATE, // 所有数据都已经处理完成
    HANDLE_ERROR     // 处理过程中发生错误
};
enum MSGBODYTYPE
{
    FILE_TYPE, // 消息体是文件
    HTML_TYPE, // 消息体是HTML页面
    EMPTY_TYPE // 消息体为空
};
enum FILEMSGBODYSTATUS
{
    FILE_BEGIN_FLAG,
    FILE_HEAD,
    FILE_CONTENT,
    FILE_COMPLATE
};

// 定义Request和Response公共部分（消息首部、消息体）
// HTTP消息基类
// 作用：提供请求和响应消息共有的属性和方法
class Message
{
public:
    Message() : status(HANDLE_INIT)
    {
    }

public:
    MSGSTATUS status;
    // 保存消息首部（存储头部字段）
    unordered_map<string, string> msgHeader;
};

class Request : public Message
{
public:
    Request() : Message()
    {
    }
    void setRequstLine(const string &requestLine)
    {
        istringstream lineStream(requestLine);
        lineStream >> requestMethod;  // 解析请求方法 GET POST 等
        lineStream >> rquestResourse; // 解析请求资源路径
        lineStream >> httpVersion;    // 解析HTTP协议版本
    }
    // 解析并添加HTTP头部字段
    // headLine 单选HTTP头部字符串：比如："Content-Type:text/html"
    void addHeaderOpt(const string &headLine)
    {
        // 注意：这里绝不能用 static 的 istringstream —— 线程池里多个工作线程会共享
        // 同一个流对象，并发写同一份缓冲会导致解析出错、key 为空，进而 pop_back 断言崩溃
        istringstream lineStream(headLine);
        string key, value;
        // 读取失败（空行或异常行）直接忽略，避免对空串做 pop_back
        if (!(lineStream >> key) || key.empty())
        {
            return;
        }
        // 头部行形如 "Content-Length: 100"，key 末尾是冒号；
        // 万一这行没有冒号，不能无条件删字符，否则会吃掉键名最后一个字母
        if (key.back() == ':')
        {
            key.pop_back();
        }
        lineStream.get();  // 跳过冒号后面的空格
        // 读取剩余部分作为值（包含空格）
        getline(lineStream, value);
        if (!value.empty() && value.back() == '\r')
        {
            value.pop_back(); // 移除末尾\r字符
        }

        // 特殊处理重要头部字段
        if (key == "Content-Length")
        {
            contentLength = stoll(value); // 转换内容长度为数值
        }
        else if (key == "Content-Type")
        {
            string::size_type semIndex = value.find(';');
            if (semIndex != string::npos)
            {
                // 保存主类型（比如：multipart/form-data）
                msgHeader[key] = value.substr(0, semIndex);
                // 解析并保存boundary参数
                string::size_type eqIndex = value.find('=', semIndex);
                key = value.substr(semIndex + 2, eqIndex - semIndex - 2);
                msgHeader[key] = value.substr(eqIndex + 1);
            }
            else
            {
                msgHeader[key] = value; // 无参数直接保存
            }
        }
        else
        {
            msgHeader[key] = value; // 普通头部直接保存
        }
    }

    // 请求消息数据成员
    string recvMsg; // 原始接收数据缓冲区
    // 请求行字段
    string requestMethod;  // HTTP请求方法（GET POST等）
    string rquestResourse; // 请求资源路径
    string httpVersion;    // HTTP协议版本
    // 请求体相关
    long long contentLength = 0; // 消息体长度（来自Content-Length头部）
    long long msgBodyRecvLen;   // 已接收的消息体长度
    // 文件上传相关
    string recvFileName;             // 接收到文件名称
    FILEMSGBODYSTATUS fileMsgStatus; // 文件消息体处理状态

    // 表单与登录相关（application/x-www-form-urlencoded）
    // 注意：这里不能用 static，因为多个线程会共享同一个对象
    unordered_map<string, string> formFields; // 解析后的表单字段
    string sessionToken;                      // Cookie 里的 sessionid
    string authUser;                          // 认证涉及的用户名
    bool authOk = false;                      // 是否通过
    string authMsg;                           // 失败原因
};
class Response : public Message
{
public:
    Response() : Message() {} // 构造函数

public:
    // 状态行字段
    string responseHttpVersion = "HTTP/1.1"; // HTTP协议版本
    string responseStatusCode;               // 响应状态码（比如：404等）
    string responseStatusDes;                // 状态描述（比如：OK，Not Found等）

    // 响应内容相关
    MSGBODYTYPE bodyType; // 消息体类型（文件、HTML、空）
    string bodyFileName; // 响应消息体对应的文件名（如果是文件类型）

    // 消息体（状态行+头部）
    string beforeBodyMsg; // 响应消息体之前的部分
    int beforeBodyMsgLen; // 响应消息体之前的部分长度（状态行+头部）

    // HTML响应相关
    string msgBody;      // HTML内容字符串
    unsigned long msgBodyLen; // HTML内容长度

    // 文件响应相关
    int fileMsgFd; // 文件描述符

    // 发送状态跟踪
    unsigned long curStatusHasSenLen; // 当前状态下已发送的数据长度

    // 认证与响应头扩展
    bool authRequest = false; // 是否是一次登录/注册的提交（区分 GET 页面与 POST 提交）
    bool authOk = false;      // 提交是否成功
    string authUser;     // 提交对应的用户名
    string authMsg;      // 失败提示
    string setCookie;    // 需要下发的 Set-Cookie 值
    string sessionToken; // 本次请求携带的 sessionid（用于注销与显示登录态）
    string contentType;  // 由文件扩展名推导出的 Content-Type

    // 断点下载（Range）相关
    string rangeHeader;  // 客户端请求头里的 Range 原值，如 "bytes=1000-1999"
    long long sendOffset = 0; // 本次实际发送的起始偏移
    long long sendCount = 0;  // 本次实际发送的字节数

    // 原始查询串（bodyFileName 已去掉 ? 之后的部分，这里保留给 /upload/status 用）
    string rawQuery;

    // 本次请求使用的 HTTP 方法，供 HandleSend 判断接口允许的方法（如 /delete 只接受 POST/DELETE）
    string requestMethod;
};

#endif