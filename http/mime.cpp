#include "mime.h"

namespace
{
    struct MineEntry
    {
        const char *ext;
        const char *type;
    };
    // 常用类型表，按扩展名升序排列便于肉眼核对（查找仍是线性，条目少无所谓）
    const MineEntry kMimeTable[] = {
        {"7z", "application/x-7z-compressed"},
        {"avi", "video/x-msvideo"},
        {"bmp", "image/bmp"},
        {"bz2", "application/x-bzip2"},
        {"c", "text/plain"},
        {"cpp", "text/plain"},
        {"css", "text/css"},
        {"csv", "text/csv"},
        {"doc", "application/msword"},
        {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {"gif", "image/gif"},
        {"gz", "application/gzip"},
        {"h", "text/plain"},
        {"htm", "text/html"},
        {"html", "text/html"},
        {"ico", "image/x-icon"},
        {"jpeg", "image/jpeg"},
        {"jpg", "image/jpeg"},
        {"js", "application/javascript"},
        {"json", "application/json"},
        {"md", "text/markdown"},
        {"mjs", "application/javascript"},
        {"mov", "video/quicktime"},
        {"mp3", "audio/mpeg"},
        {"mp4", "video/mp4"},
        {"mpeg", "video/mpeg"},
        {"oga", "audio/ogg"},
        {"ogg", "audio/ogg"},
        {"ogv", "video/ogg"},
        {"otf", "font/otf"},
        {"pdf", "application/pdf"},
        {"png", "image/png"},
        {"ppt", "application/vnd.ms-powerpoint"},
        {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
        {"rar", "application/vnd.rar"},
        {"svg", "image/svg+xml"},
        {"tar", "application/x-tar"},
        {"ttf", "font/ttf"},
        {"txt", "text/plain"},
        {"wasm", "application/wasm"},
        {"wav", "audio/wav"},
        {"webm", "video/webm"},
        {"webp", "image/webp"},
        {"woff", "font/woff"},
        {"woff2", "font/woff2"},
        {"xls", "application/vnd.ms-excel"},
        {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {"xml", "application/xml"},
        {"zip", "application/zip"}};

    const size_t kMimeCount = sizeof(kMimeTable) / sizeof(kMimeTable[0]);
    // 这几类都是文本，需要显式带字符集，否则中文会乱码
    bool isTextType(const char *type)
    {
        if (type == nullptr)
        {
            return false;
        }
        return strncmp(type, "text/", 5) == 0 ||
               strcmp(type, "application/json") == 0 ||
               strcmp(type, "application/javascript") == 0 ||
               strcmp(type, "application/xml") == 0 ||
               strcmp(type, "image/svg+xml") == 0;
    }
}

// 取文件名的小写扩展名（不含点），没有扩展名时返回空串
string extensionOf(const string &fileName)
{ 
    // 只看最后一段路径，避免 "a.b/c" 这种把目录名当扩展名
    string::size_type slash = fileName.find_last_of('/');
    string name = (slash == std::string::npos) 
    ? fileName : fileName.substr(slash + 1);
    string::size_type dot = name.rfind('.');
    if(dot == string::npos || dot == name.length() - 1)
    {
        return "";
    }
    string ext = name.substr(dot + 1);
    for (size_t i = 0; i < ext.size(); ++i)
    {
        ext[i] = (char)std::tolower((unsigned char)ext[i]);
    }
    return ext;
}
// 按扩展名查 MIME，未命中返回 nullptr
const char *mimeByExtension(const string &ext)
{
    if (ext.empty())
    {
        return nullptr;
    }
    for (size_t i = 0; i < kMimeCount; i++)
    {
        if (ext == kMimeTable[i].ext)
        {
            return kMimeTable[i].type;
        }
    }
    return nullptr;
}
// 生成完整的 Content-Type 头值
// 文本类类型会自动追加 "; charset=UTF-8"
string mimeTypeOf(const string &fileName)
{
    // 原来对返回的临时 string 取 .c_str()，语句一结束临时对象就析构，
    // type 立刻悬空；而且拿不到 nullptr，下面 if (type == nullptr) 永远不成立
    const char *type = mimeByExtension(extensionOf(fileName));
    if (type == nullptr)
    {
        // 未知类型统一按二进制流处理，浏览器会走下载
        return "application/octet-stream";
    }
    if (isTextType(type))
    {
        return std::string(type) + "; charset=UTF-8";
    }
    return type;
}
