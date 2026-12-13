/* 功能：用户注册与登录校验（精简版：仅本地文件存储）
 *
 * 扩展版支持 MySQL 与文件双后端，那套为了保持接口一致多写了约 300 行。
 * 精简版只留文件后端：一个文本文件、一行一个账号，格式是
 *     用户名 \t 盐 \t 口令散列
 * 口令不存明文，每个用户独立随机盐。
 */

#ifndef USER_AUTH_H
#define USER_AUTH_H
using namespace std;

#include <string>
struct sqlite3; // 前置声明，头文件不把 sqlite3.h 泄给上层
#include <mutex>

class UserAuth
{
public:
    static UserAuth &instance();
    // 初始化用户存储，默认路径为 "db/users.db"
    bool init(const string &storePath = "db/users.db");
    bool registerUser(const string &user, const string &password, string &err);
    bool checkUser(const string &user, const string &password, string &err);
    // 进程退出前可主动关闭，析构里也会关一次
    void close();

private:
    UserAuth();
    ~UserAuth();
    UserAuth(const UserAuth &) = delete;
    UserAuth &operator=(const UserAuth &) = delete;


    // 账号规则：3~32 位，只允许字母数字下划线；口令 6~64 位

    static bool validUserName(const string &user);
    static bool validPassword(const string &password);

    // 执行一条无参 SQL，失败时打日志
    bool exec(const char *sql);  

    sqlite3 *m_db;    // sqlite3 数据库句柄
    std::string m_storePath; // sqlite3 数据库文件路径
    std::mutex m_mutex; // 进程内串行化；跨进程靠 sqlite 的文件锁 + busy_timeout
};

#endif // USER_AUTH_H
