/* 功能：HTTP 层的通用小工具
 *
 * 原项目把 URL 原样拼成文件路径（filedir/ + 请求资源），既没做百分号解码，
 * 也没拦 ".."，一个 GET /download/../../etc/passwd 就能读到系统文件。
 * 这里的 resolveUnderRoot 就是补这个洞；顺带把表单解析、Cookie 取值、
 * HTML 转义一起收进来，避免在事件处理代码里散落字符串处理。
 */

#ifndef HTTP_UTIL_H
#define HTTP_UTIL_H


#include <string>
#include <unordered_map>
#include <cctype>
#include <cstdio>
#include <vector>
#include <sstream>

using namespace std;

// 百分号解码；plusAsSpace 为 true 时把 '+' 还原成空格（表单编码规则）
string urlDecode(const string &text,bool plusAsSpace =false);

// 路径段百分号编码：把文件名编码成可安全放进 href/action 的形式（保留 RFC 3986 unreserved）
string urlEncodePathSegment(const string &text);

// 解析 application/x-www-form-urlencoded 的请求体，得到键值对
unordered_map<string, string> parseFormBody(const string &body);

// 去掉 URL 里的查询串，只保留路径部分
string stripQuery(const string &url);

// 把请求路径安全地解析到 root 目录下
// 逐段处理 "." 与 ".."，任何试图跳出 root 的路径都返回 false
bool resolveUnderRoot(const string &root, const string &requestPath, string &outPath);

// 从 "a=1; sessionid=xxx" 这种 Cookie 头里取指定名字的值，取不到返回空串
string cookieValue(const string &cookieHeader, const string &name);

// 输出到 HTML 前做转义，避免用户名里的 < > 破坏页面结构
string htmlEscape(const string &text);

#endif 