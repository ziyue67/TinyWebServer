/* 功能：断点续传上传管理器（支持乱序分片 / 并发上传）
 *
 * 1：乱序与并发。进度不再是"文件有多大"，而是"收到了哪些区间"。
 *    区间记录在 .ranges 文件里，每次写入后合并落盘；多个线程往不同偏移写、
 *    按任意顺序写都能正确累计。写入用 pwrite，不共享文件偏移，天然并发安全。
 *
 * 2：同名同大小但内容不同不会误判。hash 由客户端按"文件内容"计算，
 *    服务端只把它当目录键；内容不同的两个文件必然落到不同的 .part 上。
 *    另外 meta 里记着总大小，后续分片的 total 与它不一致时直接拒绝。
 *
 * 3：未完成的上传会被清理。cleanupStale() 按 .part 的 mtime 删除超时的
 *    三件套，避免磁盘被半截文件占满。
 *
 * 4：合并前做总量校验。只有区间完整覆盖 [0, total-1]、且 .part 实际大小
 *    等于 total 时，才 rename 进正式目录。
 *
 * 目录结构：
 *     filedir/.upload/<hash>.part     数据（空洞部分为 0）
 *     filedir/.upload/<hash>.meta     一行：文件名 \t 总字节数
 *     filedir/.upload/<hash>.ranges   每行 "start end"，升序且已合并
 */

#ifndef UPLOAD_SESSION_H
#define UPLOAD_SESSION_H

#include <string>
#include <mutex>
#include <vector>
using namespace std;
class UploadManager
{
public:
    // 返回单例对象
    static UploadManager &instance();
    // dir 是分片暂存目录，通常是 filedir/.upload
    bool init(const string &dir = "filedir/.upload");

    // 已收到的区间，形如 "0-1048575,2097152-3145727"；没有记录返回空串
    // 客户端据此挑出空洞继续传，也就同时支持了乱序与并发
    string receivedRanges(const string &hash);
    // 已收到的总字节数（区间长度之和），用于日志与进度显示
    long long receivedBytes(const string &hash);

    // 该 hash 记录的文件总大小；没有记录返回 - 1
    long long totalSize(const string &hash);

    // 写入一个分片。start 可以是任意偏移，不要求连续
    //   finished 输出参数：true 表示区间已覆盖完整并已合并进 filedir/
    //   expectMd5 可选：非空时要求为 32 位十六进制，全部收齐后对合并前文件做全量 MD5 校验，
    //   不一致则清理三件套并返回失败（调用方需重新上传）
    bool writeChunk(const std::string &hash, const std::string &fileName,
                    long long total, long long start,
                    const char *data, size_t len,
                    bool &finished, std::string &err,
                    const std::string &expectMd5 = "");
    // 放弃某个未完成的上传，删除三件套
    void abort(const string &hash);
    // 清理超过 maxIdleSec 秒没更新的未完成上传，返回清理个数
    int cleanupStale(int maxIdleSec);

private:
    UploadManager();
    UploadManager(const UploadManager &) = delete;
    // 禁止拷贝赋值，避免多个实例同时操作同一目录
    UploadManager &operator=(const UploadManager &) = delete;

    // 闭区间 [start, end]
    struct Range
    {
        long long start;
        long long end;
    };
    string partPath(const string &hash) const;   // 返回 .part 文件路径
    string metaPath(const string &hash) const;   // 返回 .meta 文件路径
    string rangesPath(const string &hash) const; // 返回 .ranges 文件路径

    // 把 one 并进已升序、互不重叠的 ranges，顺带合并相邻区间
    static void mergeInto(vector<Range> &ranges, const Range &one);
    // 判断 ranges 是否恰好覆盖 [0, total-1]
    static bool coversAll(const std::vector<Range> &ranges, long long total);

    // 读取 ranges 文件，返回 false 表示文件不存在或格式错误
    bool loadRanges(const string &hash, vector<Range> &out);
    // 保存 ranges 文件，返回 false 表示写入失败
    bool saveRanges(const string &hash, const vector<Range> &ranges);

    string m_dir;
    std::mutex m_mutex; // 保护 meta / ranges / rename 这一组动作
};

#endif