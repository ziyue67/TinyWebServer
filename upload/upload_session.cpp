#include "upload_session.h"
#include <cstdio>  //使用 std::remove()、std::rename() 等函数
#include <cstring> //使用 std::memset()、std::memcpy() 等函数
#include <cstdlib> //使用 std::strtol()、std::strtoll()、std::strtoull() 等函数
#include <cerrno>  //使用 errno、EEXIST、ENOENT 等宏
#include <ctime>
#include <fstream>
#include <sstream>
#include <algorithm>

#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h> // 使用 pwrite()、pread()、unlink()、rename() 等函数
#include <dirent.h> // 为了使用 opendir()、readdir()、closedir() 等函数

#include "../log/log.h"
#include "../utils/md5.h"

namespace // 命名空间
{
    // 只取文件名本身，拒绝任何带路径分隔符的输入（防止 ../ 逃出 filedir）
    string safeBaseName(const string &name)
    {
        string::size_type slash = name.find_last_of('/');
        string base = (slash == string::npos) ? name : name.substr(slash + 1);
        if (base.empty() || base == "." || base == "..")
        {
            return "";
        }
        if (base.find('\\') != string::npos || base.find('\0') != string::npos)
        {
            return "";
        }
        return base;
    }
    // 递归创建目录
    bool makeDirs(const string &path)
    {
        string cur;
        for (size_t i = 0; i < path.size(); ++i)
        {
            cur.push_back(path[i]);
            if (path[i] == '/' || i + 1 == path.size())
            {
                string dir = cur;
                while (dir.size() > 1 && dir[dir.size() - 1] == '/')
                {
                    dir.pop_back();
                }
                if (dir.empty())
                {
                    continue;
                }
                if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST)
                {
                    return false;
                }
            }
        }
        return true;
    }
}

// 返回单例对象
UploadManager &UploadManager::instance()
{
    static UploadManager inst;
    return inst;
}

UploadManager::UploadManager()
{
}
// dir 是分片暂存目录，通常是 filedir/.upload
bool UploadManager::init(const string &dir)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_dir = dir;
    if (!makeDirs(m_dir))
    { // 判断目录是否存在，不存在则创建
        LOGE << "上传暂存目录创建失败：" << m_dir;
        return false;
    }
    LOGI << "断点续传目录就绪：" << m_dir;
    return true;
}

// 返回 .part 文件路径
string UploadManager::partPath(const string &hash) const
{
    return m_dir + "/" + hash + ".part";
}
// 返回 .meta 文件路径
string UploadManager::metaPath(const string &hash) const
{
    return m_dir + "/" + hash + ".meta";
}
// 返回 .ranges 文件路径
string UploadManager::rangesPath(const string &hash) const
{
    return m_dir + "/" + hash + ".ranges";
}
// ---------------------------------------------------------------- 区间运算
// ranges 始终维持"升序、互不重叠、且相邻区间已合并"三个不变量
// 把 one 并进已升序、互不重叠的 ranges，顺带合并相邻区间
void UploadManager::mergeInto(vector<Range> &ranges, const Range &one)
{
    // 跳过完全落在 one 之前且不与它相邻的区间
    size_t pos = 0;
    while (pos < ranges.size() && ranges[pos].end + 1 < one.start)
    {
        ++pos; // 跳过
    }
    Range merged = one; // 待合并的区间
    size_t endPos = pos;
    // 跳过完全落在 merged 之后且不与它相邻的区间
    while (endPos < ranges.size() && ranges[endPos].start <= merged.end + 1)
    {
        if (ranges[endPos].start < merged.start)
        {
            merged.start = ranges[endPos].start;
        }
        if (ranges[endPos].end > merged.end)
        {
            merged.end = ranges[endPos].end;
        }
        ++endPos;
    }
    ranges.erase(ranges.begin() + pos, ranges.begin() + endPos); // 删除 pos 到 endPos-1 的区间
    ranges.insert(ranges.begin() + pos, merged);                 // 插入合并后的区间
}
// 判断 ranges 是否恰好覆盖 [0, total-1]
bool UploadManager::coversAll(const std::vector<Range> &ranges, long long total)
{
    // 只要 ranges 中有且仅有一个区间，且该区间的起点为 0，终点为 total-1，则说明覆盖了整个范围
    return ranges.size() == 1 && ranges[0].start == 0 && ranges[0].end == total - 1;
}
// 读取 ranges 文件，返回 false 表示文件不存在或格式错误
bool UploadManager::loadRanges(const string &hash, vector<Range> &out)
{
    out.clear(); // 清空输出参数

    // 读取 .ranges 文件
    ifstream ifs(rangesPath(hash).c_str()); // 打开文件
    if (!ifs.is_open())
    {                // 文件不存在或无法打开
        return true; // 还没有记录，等价于空区间
    }
    string line;
    while (getline(ifs, line))
    {                                                                      // 逐行读取
        istringstream iss(line);                                           // 解析每一行
        Range r;                                                           // 解析区间
        if ((iss >> r.start >> r.end) && r.start >= 0 && r.start <= r.end) // 解析成功且合法
        {
            out.push_back(r); // 添加到输出参数
        }
    }
    return true; // 读取成功
}
// 保存 ranges 文件，返回 false 表示写入失败
bool UploadManager::saveRanges(const string &hash, const vector<Range> &ranges)
{
    string tmp = rangesPath(hash) + ".tmp";           // 临时文件路径
    ofstream ofs(tmp.c_str(), ios::out | ios::trunc); // 打开临时文件
    if (!ofs.is_open())
    { // 判断是否打开成功
        return false;
    }
    for (size_t i = 0; i < ranges.size(); ++i)
    {                                                           // 遍历每个区间
        ofs << ranges[i].start << ' ' << ranges[i].end << '\n'; // 写入区间到临时文件
    }
    ofs.close(); // 关闭临时文件
    // 先写临时文件再改名，避免写一半被杀导致区间记录损坏
    if (rename(tmp.c_str(), rangesPath(hash).c_str()) != 0)
    {                        // 判断改名是否成功
        remove(tmp.c_str()); // 删除临时文件
        return false;
    }
    return true;
}

// 已收到的区间，形如 "0-1048575,2097152-3145727"；没有记录返回空串
// 客户端据此挑出空洞继续传，也就同时支持了乱序与并发
string UploadManager::receivedRanges(const string &hash)
{
    std::lock_guard<std::mutex> lock(m_mutex); // 保护 meta / ranges / rename 这一组动作
    vector<Range> ranges;
    loadRanges(hash, ranges); // 读取 ranges 文件
    string out;
    for (size_t i = 0; i < ranges.size(); i++)
    { // 判断区间是否为空
        if (i > 0)
        {
            out += ","; // 添加逗号分隔符
        }
        out += to_string(ranges[i].start) + "-" + to_string(ranges[i].end); // 添加区间字符串
    }
    return out;
}
// 已收到的总字节数（区间长度之和），用于日志与进度显示
long long UploadManager::receivedBytes(const string &hash)
{
    std::lock_guard<std::mutex> lock(m_mutex); // 保护 meta / ranges / rename 这一组动作
    vector<Range> ranges;                      // 存储已收到的区间
    loadRanges(hash, ranges);                  // 读取 ranges 文件
    long long sum = 0;
    for (size_t i = 0; i < ranges.size(); ++i)
    {
        sum += ranges[i].end - ranges[i].start + 1; // 计算已收到的总字节数
    }
    return sum;
}
// 该 hash 记录的文件总大小；没有记录返回 - 1
long long UploadManager::totalSize(const string &hash)
{
    std::lock_guard<std::mutex> lock(m_mutex); // 保护 meta / ranges / rename 这一组动作
    ifstream mf(metaPath(hash).c_str());
    if (!mf.is_open())
    {
        return -1; // meta 文件不存在，说明没有记录
    }
    string line;
    if (!getline(mf, line))
    {
        return -1; // meta 文件为空，说明没有记录
    }
    string::size_type tab = line.find('\t');
    if (tab == string::npos)
    {
        return -1; // meta 文件格式错误，说明没有记录
    }
    return atoll(line.substr(tab + 1).c_str()); // 返回文件总大小
}
// 写入一个分片。start 可以是任意偏移，不要求连续
//   finished 输出参数：true 表示区间已覆盖完整并已合并进 filedir/
bool UploadManager::writeChunk(const std::string &hash, const std::string &fileName, long long total, long long start, const char *data, size_t len, bool &finished, std::string &err, const std::string &expectMd5)
{
    finished = false;                     // 初始化 finished 输出参数
    if (hash.empty() || hash.size() > 64) // 判断 hash 是否为空或长度超过 64
    {
        err = "hash 非法";
        return false;
    }
    string base = safeBaseName(fileName); // 获取安全的文件名
    if (base.empty() || base.size() > 255)
    { // 判断文件名是否为空或长度超过 255
        err = "文件名非法";
        return false;
    }
    if (total <= 0 || start < 0 || len == 0) // 第一片 start 就是 0，原来写成 start <= 0 会把所有上传的首片拒掉
    { // 判断 total、start、len 是否为非法值
        err = "分片参数非法";
        return false;
    }
    if (start + (long long)len > total)
    { // 判断分片的结束位置是否超过总大小
        err = "分片参数非法";
        return false;
    }
    // 可选的全文件 MD5：非空必须是 32 位十六进制，统一转小写后再比对
    string md5lower = expectMd5;
    for (size_t i = 0; i < md5lower.size(); ++i)
    {
        char ch = md5lower[i];
        if (ch >= 'A' && ch <= 'F')
        {
            md5lower[i] = (char)(ch - 'A' + 'a');
        }
    }
    if (!md5lower.empty())
    {
        if (md5lower.size() != 32)
        {
            err = "md5 参数非法（应为 32 位十六进制）";
            return false;
        }
        for (size_t i = 0; i < md5lower.size(); ++i)
        {
            char ch = md5lower[i];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
            {
                err = "md5 参数非法（应为 32 位十六进制）";
                return false;
            }
        }
    }
    std::lock_guard<std::mutex> lk(m_mutex); // 保护 meta / ranges / rename 这一组动作
    string part = partPath(hash);            // 获取 .part 文件路径
    string meta = metaPath(hash);            // 获取 .meta 文件路径

    // 1：meta 校验。已有记录时，总大小必须一致，否则说明这是另一个文件了
    long long oldTotal = -1; // 获取已有记录的总大小
    {
        ifstream mf(meta.c_str()); // 获取meat文件输入流
        if (mf.is_open())
        {                // 判断 meta 文件是否存在
            string line; // 读取 meta 文件的第一行
            if (getline(mf, line))
            {                                            // 判断是否成功读取到第一行
                string::size_type tab = line.find('\t'); // 查找制表符的位置
                if (tab != string::npos)
                {                                                   // 判断是否找到制表符
                    oldTotal = atoll(line.substr(tab + 1).c_str()); // 解析总大小
                }
            }
        }
    }
    if (oldTotal != -1 && oldTotal != total) // 判断已有记录的总大小是否与当前上传的总大小一致
    {
        err = "该标识已有未完成上传，总大小为 " + to_string(oldTotal) +
              "，与本次 " + to_string(total) + " 不一致";
        return false;
    }
    // 2：首次写入时记录文件名与总大小
    if (oldTotal < 0)
    {
        string tmpMeta = meta + ".tmp";                      // 临时 meta 文件路径
        ofstream mf(tmpMeta.c_str(), ios::out | ios::trunc); // 打开临时 meta 文件
        if (!mf.is_open())
        {
            err = "上传元信息写入失败";
            return false;
        }
        mf << base << '\t' << total << '\n'; // 写入文件名和总大小
        mf.close();                          // 关闭临时 meta 文件
        if (rename(tmpMeta.c_str(), meta.c_str()) != 0)
        { // 改名临时 meta 文件为正式 meta 文件
            remove(tmpMeta.c_str());
            err = "上传元信息落盘失败";
            return false;
        }
    }
    // 3：按偏移写入，不要求连续 —— pwrite 不共享文件偏移，多线程可并发
    int fd = open(part.c_str(), O_WRONLY | O_CREAT, 0644); // 打开 .part 文件
    if (fd < 0)
    {
        err = string("分片文件打开失败：") + strerror(errno);
        return false;
    }
    size_t written = 0; // 已写入的字节数
    while (written < len)
    {
        ssize_t n = pwrite(fd, data + written, len - written, (off_t)(start + (long long)written)); // 写入分片数据
        if (n <= 0)
        { // 写入失败
            if (errno == EINTR)
            {
                continue;
            }
            err = string("分片写入失败：") + strerror(errno);
            close(fd);
            return false;
        }
        written += (size_t)n; // 更新已写入的字节数
    }
    // 先落盘再记进度，顺序反了会出现"进度说收了、数据还在页缓存外"
    fsync(fd); // 强制刷新文件数据到磁盘
    close(fd); // 关闭 .part 文件
    // 4：更新 ranges 文件
    // 4：更新区间记录
    vector<Range> ranges;     // 存储已收到的区间
    loadRanges(hash, ranges); // 读取 ranges 文件
    Range one;
    one.start = start;                    // 设置新分片的起始位置
    one.end = start + (long long)len - 1; // 设置新分片的结束位置
    mergeInto(ranges, one);               // 将新分片合并到已收到的区间中
    if (!saveRanges(hash, ranges))
    { // 保存 ranges 文件失败
        err = "区间记录落盘失败";
        return false;
    }
    long long got = 0; // 计算已收到的总字节数
    for (size_t i = 0; i < ranges.size(); ++i)
    {
        got += ranges[i].end - ranges[i].start + 1; // 累加每个区间的长度
    }
    // 5：全部收齐 → 校验大小 → 合并进正式目录
    if (coversAll(ranges, total))
    {
        struct stat st;
        if (stat(part.c_str(), &st) != 0 || (long long)st.st_size != total)
        { // 校验 .part 文件大小是否与总大小一致
            err = "区间已覆盖完整，但文件实际大小与总大小不符，拒绝合并";
            return false;
        }
        // 可选的全文件 MD5 校验：在合并进 filedir 之前对 .part 计算摘要，
        // 不一致时清理三件套并报错，避免把损坏/错配的文件当正式文件发布
        if (!md5lower.empty())
        {
            string actualMd5;
            if (!wbe_md5::md5FileHex(part, actualMd5))
            {
                err = "全文件 MD5 计算失败";
                return false;
            }
            if (actualMd5 != md5lower)
            {
                remove(part.c_str());
                remove(meta.c_str());
                remove(rangesPath(hash).c_str());
                err = "全文件 MD5 校验不一致，已清理服务端分片";
                LOGE << "全文件 MD5 校验不一致，hash=" << hash << " 期望 " << md5lower << " 实际 " << actualMd5;
                return false;
            }
            LOGI << "全文件 MD5 校验通过：" << base << " " << actualMd5;
        }
        string finalDir = m_dir; // 最终文件移出暂存目录到上一级（filedir/.upload -> filedir），否则网页列表看不到上传的文件
        string::size_type slash = finalDir.find_last_of('/');
        finalDir = (slash == string::npos) ? string(".") : finalDir.substr(0, slash);
        string finalPath = finalDir + "/" + base; // 构建最终文件路径
        if (rename(part.c_str(), finalPath.c_str()) != 0)
        { // 将 .part 文件重命名为最终文件
            err = std::string("合并失败：") + strerror(errno);
            return false;
        }
        remove(meta.c_str());             // 删除 .meta 文件
        remove(rangesPath(hash).c_str()); // 删除 .ranges 文件
        finished = true;                  // 设置 finished 输出参数为 true，表示上传完成
        LOGI << "断点续传完成：" << base << " ，共 " << total << " 字节";
        return true; // 返回成功
    }
    LOGI << "上传分片 " << base << " [" << start << ", " << (start + (long long)len)
         << ") ，已收 " << got << "/" << total << " 字节，共 "
         << ranges.size() << " 段";
    return true; // 返回成功
}
// 放弃某个未完成的上传，删除三件套
void UploadManager::abort(const string &hash)
{
    std::lock_guard<std::mutex> lock(m_mutex); // 保护 meta / ranges / rename 这一组动作
    remove(partPath(hash).c_str());            // 删除 .part 文件
    remove(metaPath(hash).c_str());            // 删除 .meta 文件
    remove(rangesPath(hash).c_str());          // 删除 .ranges 文件
    LOGI << "已放弃未完成的上传：" << hash;
}
// 清理超过 maxIdleSec 秒没更新的未完成上传，返回清理个数
int UploadManager::cleanupStale(int maxIdleSec)
{
    if (maxIdleSec <= 0)
    { // 如果 maxIdleSec 小于等于 0，直接返回 0，表示没有清理操作
        return 0;
    }
    std::lock_guard<std::mutex> lk(m_mutex);
    DIR *dir = opendir(m_dir.c_str()); // 打开上传暂存目录
    if (dir == nullptr)
    { // 如果目录打开失败，返回 0，表示没有清理操作
        return 0;
    }
    time_t now = time(nullptr);   // 获取当前时间
    int removed = 0;              // 记录已清理的上传数量
    struct dirent *ent = nullptr; // 定义目录项指针
    while ((ent = readdir(dir)) != nullptr)
    {
        string name = ent->d_name; // 获取目录项名称
        // 只看 .part，它的 mtime 代表这个上传最后一次活动
        if (name.size() <= 5 || name.compare(name.size() - 5, 5, ".part") != 0)
        {
            continue;
        }
        string hash = name.substr(0, name.size() - 5); // 提取 hash 值
        string part = partPath(hash);                  // 获取 .part 文件
        struct stat st;
        if (stat(part.c_str(), &st) != 0) // 判断 .part 文件是否存在或获取文件状态失败
        {
            continue; // 如果获取文件状态失败，跳过该文件
        }
        if (now - st.st_mtime < maxIdleSec) // 如果文件的最后修改时间距离当前时间小于 maxIdleSec，说明该上传仍然活跃，跳过该文件
        {
            continue;
        }
        remove(part.c_str());             // 删除 .part 文件
        remove(metaPath(hash).c_str());   // 删除 .meta 文件
        remove(rangesPath(hash).c_str()); // 删除 .ranges 文件
        ++removed;                        // 统计已清理的上传数量
        LOGI << "清理超时未完成的上传：" << hash;
    }
    closedir(dir); // 关闭目录
    if (removed > 0)  // 如果有清理操作，打印日志记录清理的上传数量
    {
        LOGI << "本轮共清理 " << removed << " 个未完成上传";
    }
    return removed;
}
