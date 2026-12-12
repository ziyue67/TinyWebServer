/* 功能：加盐口令散列与随机串
 *
 * 精简版用 FNV-1a 代替扩展版那份 190 行的 SHA-256，为的是压掉行数。
 * 它没有密码学强度，只保证"不存明文、同口令不同盐散列不同"，
 * 足以应付教学演示；真要上线请换回 SHA-256 或 bcrypt。
 */

#ifndef HASH_H
#define HASH_H
#include <string>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <unistd.h>
using namespace std;

inline string simpleHash(const string &salt, const string &password)
{
    uint64_t h = 1469598103934665603ULL; // FNV-1a 64 位初始值
    string data = salt + ":" + password;
    for (size_t i = 0; i < data.size();i++){
        // 原来少了 =，这句算完就丢了：h 只被乘了 data.size() 次，
        // 于是散列值只跟"盐+口令"的长度有关，内容不同也会撞成同一个值
        h ^= (unsigned char)data[i];
        h *= 1099511628211ULL;
    }
    char buf[20];
    // 原写成 size(buf)：C++11 没有 std::size，编译直接报错；
    // 格式串还漏了 %，会让所有口令都散列成字面量 "016llx"（等于不校验密码）
    snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
    return buf;
}
// 生成 2n 位十六进制随机串（会话 token、盐）
inline string randomHex(size_t bytes){
    static bool seeded = false;
    if(!seeded){
        srand((unsigned int)(time(nullptr) ^ (getpid() << 8)));
        seeded = true;
    }
    static const char *kHex = "0123456789abcdef";
    string out;
    out.reserve(bytes * 2);
    for (size_t i = 0; i < bytes * 2;++i){
        // 原写成 rand() * 0x0F：下标最大到 15*RAND_MAX，越界读堆内存
        out.push_back(kHex[rand() & 0x0F]);
    }
    return out;
}

#endif