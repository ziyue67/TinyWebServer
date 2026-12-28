#ifndef WBE_MD5_H
#define WBE_MD5_H

// 轻量 MD5 实现（RFC 1321），仅用于上传完成后的全文件完整性校验。
// 头文件内联实现，不引入额外库依赖；不用于口令存储或签名等安全用途。

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace wbe_md5
{

struct Md5Ctx
{
    uint32_t a, b, c, d;
    uint64_t total;           // 已喂入的字节数
    unsigned char buf[64];    // 未满一块的残余数据
    size_t used;              // buf 中有效字节数
};

inline uint32_t rotl32(uint32_t x, uint32_t n)
{
    return (x << n) | (x >> (32 - n));
}

inline void md5Transform(uint32_t st[4], const unsigned char block[64])
{
    static const uint32_t K[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
    static const unsigned char S[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

    uint32_t M[16];
    for (int i = 0; i < 16; ++i)
    {
        M[i] = (uint32_t)block[i * 4] | ((uint32_t)block[i * 4 + 1] << 8) |
               ((uint32_t)block[i * 4 + 2] << 16) | ((uint32_t)block[i * 4 + 3] << 24);
    }

    uint32_t A = st[0], B = st[1], C = st[2], D = st[3];
    for (int i = 0; i < 64; ++i)
    {
        uint32_t f, g;
        if (i < 16)
        {
            f = (B & C) | (~B & D);
            g = (uint32_t)i;
        }
        else if (i < 32)
        {
            f = (D & B) | (~D & C);
            g = (uint32_t)((5 * i + 1) % 16);
        }
        else if (i < 48)
        {
            f = B ^ C ^ D;
            g = (uint32_t)((3 * i + 5) % 16);
        }
        else
        {
            f = C ^ (B | ~D);
            g = (uint32_t)((7 * i) % 16);
        }
        uint32_t tmp = D;
        D = C;
        C = B;
        B = B + rotl32(A + f + K[i] + M[g], S[i]);
        A = tmp;
    }
    st[0] += A;
    st[1] += B;
    st[2] += C;
    st[3] += D;
}

inline void md5Init(Md5Ctx &c)
{
    c.a = 0x67452301u;
    c.b = 0xefcdab89u;
    c.c = 0x98badcfeu;
    c.d = 0x10325476u;
    c.total = 0;
    c.used = 0;
}

inline void md5Update(Md5Ctx &c, const void *data, size_t len)
{
    const unsigned char *p = static_cast<const unsigned char *>(data);
    c.total += len;

    if (c.used > 0)
    {
        size_t take = 64 - c.used;
        if (take > len)
        {
            take = len;
        }
        memcpy(c.buf + c.used, p, take);
        c.used += take;
        p += take;
        len -= take;
        if (c.used == 64)
        {
            uint32_t st[4] = {c.a, c.b, c.c, c.d};
            md5Transform(st, c.buf);
            c.a = st[0];
            c.b = st[1];
            c.c = st[2];
            c.d = st[3];
            c.used = 0;
        }
    }
    while (len >= 64)
    {
        uint32_t st[4] = {c.a, c.b, c.c, c.d};
        md5Transform(st, p);
        c.a = st[0];
        c.b = st[1];
        c.c = st[2];
        c.d = st[3];
        p += 64;
        len -= 64;
    }
    if (len > 0)
    {
        memcpy(c.buf, p, len);
        c.used = len;
    }
}

inline void md5Final(Md5Ctx &c, unsigned char out[16])
{
    uint64_t bits = c.total * 8;
    unsigned char pad = 0x80;
    md5Update(c, &pad, 1);
    unsigned char zero = 0;
    while (c.used != 56)
    {
        md5Update(c, &zero, 1);
    }
    unsigned char lenBuf[8];
    for (int i = 0; i < 8; ++i)
    {
        lenBuf[i] = (unsigned char)(bits >> (8 * i));
    }
    md5Update(c, lenBuf, 8); // 恰好填满最后一块并触发变换

    uint32_t vals[4] = {c.a, c.b, c.c, c.d};
    for (int i = 0; i < 4; ++i)
    {
        for (int j = 0; j < 4; ++j)
        {
            out[i * 4 + j] = (unsigned char)(vals[i] >> (8 * j));
        }
    }
}

// 对磁盘文件计算全文件 MD5，输出 32 位小写十六进制串
inline bool md5FileHex(const std::string &path, std::string &hexOut)
{
    FILE *fp = fopen(path.c_str(), "rb");
    if (fp == nullptr)
    {
        return false;
    }
    Md5Ctx c;
    md5Init(c);
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
    {
        md5Update(c, buf, n);
    }
    int ferr = ferror(fp);
    fclose(fp);
    if (ferr)
    {
        return false;
    }
    unsigned char digest[16];
    md5Final(c, digest);
    static const char *hexDigits = "0123456789abcdef";
    hexOut.clear();
    hexOut.reserve(32);
    for (int i = 0; i < 16; ++i)
    {
        hexOut.push_back(hexDigits[digest[i] >> 4]);
        hexOut.push_back(hexDigits[digest[i] & 0x0f]);
    }
    return true;
}

} // namespace wbe_md5

#endif // WBE_MD5_H
