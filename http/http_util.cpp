#include "http_util.h"
#include <cctype>
#include <cstdio>
#include <vector>
#include <sstream>

namespace
{

    // 十六进制字符转数值，非法返回 -1
    int hexValue(char c)
    {
        if (c >= '0' && c <= '9')
        {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f')
        {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F')
        {
            return c - 'A' + 10;
        }
        return -1;
    }
    vector<std::string> splitKeepEmpty(const string &text, char sep)
    {
        vector<string> parts;
        string cur;
        for (size_t i = 0; i < text.size(); i++)
        {
            if (text[i] == sep)
            {
                parts.push_back(cur);
                cur.clear();
            }
            else
            {
                cur.push_back(text[i]);
            }
        }
        parts.push_back(cur);
        return parts;
    }
}

// 百分号解码；plusAsSpace 为 true 时把 '+' 还原成空格（表单编码规则）
string urlDecode(const string &text, bool plusAsSpace)
{
    string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++)
    {
        char c = text[i];

        if (c == '%' && i + 2 < text.size())
        {
            int hi = hexValue(text[i + 1]);
            int lo = hexValue(text[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        if (c == '+' && plusAsSpace)
        {
            out.push_back(' ');
            continue;
        }
        out.push_back(c);
    }
    return out;
}

// 路径段百分号编码：只保留 A-Z a-z 0-9 - . _ ~，其余字节按 %XX 编码。
// 用于把服务端文件名拼进 href / form action，中文、空格、#、%、? 等都能正确回传。
string urlEncodePathSegment(const string &text)
{
    static const char *hexDigits = "0123456789ABCDEF";
    string out;
    out.reserve(text.size() * 3);
    for (size_t i = 0; i < text.size(); ++i)
    {
        unsigned char c = static_cast<unsigned char>(text[i]);
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
        if (unreserved)
        {
            out.push_back(static_cast<char>(c));
        }
        else
        {
            out.push_back('%');
            out.push_back(hexDigits[(c >> 4) & 0x0F]);
            out.push_back(hexDigits[c & 0x0F]);
        }
    }
    return out;
}

// 解析 application/x-www-form-urlencoded 的请求体，得到键值对
unordered_map<string, string> parseFormBody(const string &body)
{
    unordered_map<std::string, std::string> fields;
    string::size_type begin = 0;
    while (begin < body.size())
    {
        string::size_type amp = body.find('&', begin);
        string pair = (amp == std::string::npos)
                          ? body.substr(begin)
                          : body.substr(begin, amp - begin);
        if (!pair.empty())
        {
            string::size_type eq = pair.find('=');
            if (eq == string::npos)
            {
                fields[urlDecode(pair, true)] = "";
            }
            else
            {
                string key = urlDecode(pair.substr(0, eq), true);
                string value = urlDecode(pair.substr(eq + 1), true);
                if (!key.empty())
                {
                    fields[key] = value;
                }
            }
        }
        if (amp == std::string::npos)
        {
            break;
        }
        begin = amp + 1;
    }
    return fields;
}
// 去掉 URL 里的查询串，只保留路径部分
string stripQuery(const string &url)
{
    string::size_type q = url.find('?');
    if (q == string::npos)
    {
        return url;
    }
    return url.substr(0, q);
}
// 把请求路径安全地解析到 root 目录下
// 逐段处理 "." 与 ".."，任何试图跳出 root 的路径都返回 false
bool resolveUnderRoot(const string &root, const string &requestPath, string &outPath)
{
    string path = stripQuery(requestPath);
    // 请求路径里出现 NUL 一律拒绝，防止截断绕过
    if (path.find('\0') != string::npos)
    {
        return false;
    }
    vector<string> stack;
    vector<string> segs = splitKeepEmpty(path, '/');
    for (size_t i = 0; i < segs.size(); ++i)
    {
        const string &seg = segs[i];
        if (seg.empty() || seg == ".")
        {
            continue;
        }
        if (seg == "..")
        {
            // 已经到根还想往上跳，说明在尝试越界
            if (stack.empty())
            {
                return false;
            }
            stack.pop_back();
            continue;
        }
        stack.push_back(seg);
    }
    string result = root;
    for (size_t i = 0; i < stack.size();++i){
        result += "/";
        result += stack[i];
    }
    outPath = result;
    return true;
}
// 从 "a=1; sessionid=xxx" 这种 Cookie 头里取指定名字的值，取不到返回空串
string cookieValue(const string &cookieHeader, const string &name)
{
    if (cookieHeader.empty() || name.empty()){
        return "";
    }
    string::size_type begin = 0;
    while (begin < cookieHeader.size()){
        string::size_type semi= cookieHeader.find(';', begin);
        string item = (semi == string::npos)
                               ? cookieHeader.substr(begin)
                               : cookieHeader.substr(begin, semi - begin);
        // 裁掉两侧空白
        string::size_type s=item.find_first_not_of(" \t");
        string::size_type e=item.find_last_not_of(" \t");
        if(s!=string::npos){
            item=item.substr(s, e - s + 1);
        }
        string::size_type eq = item.find('=');
        if(eq!=string::npos){
            string key = item.substr(0, eq);
            if (key == name)
            {
                return item.substr(eq + 1);
            }
        }
        if(semi ==string::npos){
            break;
        }
        begin = semi + 1;
    }
    return "";
}
// 输出到 HTML 前做转义，避免用户名里的 < > 破坏页面结构
string htmlEscape(const string &text)
{
    string out;
    out.reserve(text.size() + 16);
    for (size_t i = 0; i < text.size(); ++i)
    {
        switch (text[i])
        {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&#39;";
            break;
        default:
            out.push_back(text[i]);
            break;
        }
    }
    return out;
}
