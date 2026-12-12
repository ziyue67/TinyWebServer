/* 功能：文件扩展名到 MIME 类型的映射
 *
 * 原项目只认两种 Content-Type：text/html 与 application/octet-stream，
 * 浏览器拿到 png/css/js 一律当二进制下载，页面必然错乱。
 * 这里改成表驱动：新增类型只需往表里加一行。
 */

#ifndef MIME_H
#define MIME_H
using namespace std;
#include <string>
#include <cctype>
#include <cstring>
// 取文件名的小写扩展名（不含点），没有扩展名时返回空串
string extensionOf(const string &fileName);
// 按扩展名查 MIME，未命中返回 nullptr
// （原来写 string 却 return nullptr，是把 nullptr 塞进 std::string，必崩）
const char *mimeByExtension(const string &ext);

// 生成完整的 Content-Type 头值
// 文本类类型会自动追加 "; charset=UTF-8"
string mimeTypeOf(const string &fileName);

#endif