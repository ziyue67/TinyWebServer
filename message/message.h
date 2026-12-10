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
        static istringstream lineStream; // 静态流对象复用
        lineStream.str(headLine);        // 设置要解析字符串
        string key, value;
        lineStream >> key; // 读取键名（比如："Content-Type:"）
        key.pop_back();    // 移除键名末尾的冒号
        lineStream.get();  // 跳过冒号后面的空格
        // 读取剩余部分作为值（包含空格）
        getline(lineStream, value);
        value.pop_back(); // 移除末尾\r字符（HTTP以\r\r结尾）

        // 特殊处理重要头部字段
        if (key == "Content-Length")
        {
            contentLengh = stoll(value); // 转换内容长度为数值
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
    long long contentLengh = 0; // 消息体长度（来自Content-Length头部）
    long long msgBodyRecvLen;   // 已接收的消息体长度
    // 文件上传相关
    string recvFileName;             // 接收到文件名称
    FILEMSGBODYSTATUS fileMsgStatus; // 文件消息体处理状态
};
class Response : public Message
{
public:
    Response() : Message()
    {
    }

public:
    string responseHttpVersion = "HTTP/1.1"; // HTTP协议版本
    string responseStatusCode;               // 响应状态码（比如：404等）
    string responseStatusDes;                // 状态描述（比如：OK，Not Found等）
    // 响应内容相关
    MSGBODYTYPE bodyType;
    string bodyFileName;
    // 消息体（状态行+头部）
    string beforeBodyMsg;
    int beforeBodyMsgLen = 0;
    // HTML响应相关
    string msgBody;                  // HTML内容字符串
    unsigned long msgBodyLen = 0;    // HTML内容长度
    // 文本相应相关
    int fileMsgFd;                    // 文件描述符
    unsigned long curStatusHasSenLen; // 当前状态下已发送的数据长度
};

#endif