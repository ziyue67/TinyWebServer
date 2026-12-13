#include "user_auth.h"

#include <sqlite3.h>

#include <cctype>
#include <string>

#include "../log/log.h"
#include "../utils/hash.h"

namespace
{

    // 表结构：username 上建 UNIQUE，重名靠约束报 SQLITE_CONSTRAINT，
    // 不用"先 SELECT 再 INSERT"那种两步做法（两步之间会有竞态窗口）
    const char *kSchema =
        "CREATE TABLE IF NOT EXISTS user ("
        "  id         INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  username   TEXT    NOT NULL UNIQUE,"
        "  salt       TEXT    NOT NULL,"
        "  passwd     TEXT    NOT NULL,"
        "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))"
        ");";

} // namespace

UserAuth &UserAuth::instance()   // 单例
{
    static UserAuth inst;
    return inst;
}

UserAuth::UserAuth() : m_db(nullptr)   // 构造函数
{
}

UserAuth::~UserAuth()   // 析构函数
{
    close();
}

void UserAuth::close()   // 进程退出前可主动关闭，析构里也会关一次
{
    std::lock_guard<std::mutex> lk(m_mutex);  
    if (m_db != nullptr)  // 如果数据库句柄不为空，则关闭数据库连接
    {
        sqlite3_close(m_db);   // 关闭数据库连接
        m_db = nullptr;
    }
}

bool UserAuth::exec(const char *sql)   // 执行一条无参 SQL，失败时打日志
{
    char *errMsg = nullptr;   // 用于存储错误信息
    if (sqlite3_exec(m_db, sql, nullptr, nullptr, &errMsg) != SQLITE_OK) 
    // 执行 SQL 语句失败
    {
        LOGE << "SQLite 执行失败：" << sql << " → "
             << (errMsg != nullptr ? errMsg : "未知错误"); // 打印错误日志
        if (errMsg != nullptr)  // 如果有错误信息，则释放内存
        {
            sqlite3_free(errMsg); // 释放错误信息内存
        }
        return false;
    }
    return true;  // 执行成功
}

bool UserAuth::validUserName(const std::string &user) // 验证用户名是否有效
{
    if (user.size() < 3 || user.size() > 32) // 用户名长度不在 3~32 位之间
    {
        return false; // 用户名无效
    }
    for (size_t i = 0; i < user.size(); ++i) // 遍历用户名的每个字符
    {
        char c = user[i];
        if (!std::isalnum((unsigned char)c) && c != '_') 
        // 如果字符不是字母、数字或下划线
        {
            return false;
        }
    }
    return true;
}

bool UserAuth::validPassword(const std::string &password)
// 验证密码是否有效
{
    return password.size() >= 6 && password.size() <= 64; 
    // 密码长度在 6~64 位之间
}

bool UserAuth::init(const std::string &storePath)
// 初始化用户存储，默认路径为 "db/users.db"
{
    std::lock_guard<std::mutex> lk(m_mutex);

    // 允许重复 init：先关掉旧句柄，避免句柄泄漏
    if (m_db != nullptr)
    {
        sqlite3_close(m_db);
        m_db = nullptr;
    }

    m_storePath = storePath;   // 设置数据库文件路径
    int rc = sqlite3_open_v2(storePath.c_str(), &m_db, 
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                             nullptr); 
    // 打开数据库文件，如果不存在则创建
    if (rc != SQLITE_OK)  // 打开数据库失败
    {
        LOGE << "用户存储打开失败：" << storePath << " → "
             << (m_db != nullptr ? sqlite3_errmsg(m_db) : "无法创建句柄");
        if (m_db != nullptr) // 如果数据库句柄不为空，则关闭数据库连接
        {
            sqlite3_close(m_db);
            m_db = nullptr;
        }
        return false;
    }

    // WAL：读写不互斥，多个进程可以同时读
    // synchronous=NORMAL：WAL 下掉电最多丢最后一个事务，比 FULL 快一个量级
    // busy_timeout：撞锁时等 3 秒再报错，而不是立刻 SQLITE_BUSY
    if (!exec("PRAGMA journal_mode=WAL"))  // 设置数据库为 WAL 模式
    {
        return false;
    }
    if (!exec("PRAGMA synchronous=NORMAL")) // 设置数据库同步模式为 NORMAL
    {
        return false;
    }
    if (!exec("PRAGMA busy_timeout=3000")) // 设置数据库忙等待时间为 3000 毫秒
    {
        return false;
    }
    if (!exec(kSchema)) // 执行创建表的 SQL 语句
    {
        return false;
    }

    // 账号总数只用来打一行日志，失败不影响使用
    int total = 0;
    sqlite3_stmt *st = nullptr; // 用于存储预编译 SQL 语句的句柄
    // 执行查询账号总数的 SQL 语句
    if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM user", -1, &st, nullptr) == SQLITE_OK)
    {
        if (sqlite3_step(st) == SQLITE_ROW) // 如果查询成功，获取查询结果
        {
            total = sqlite3_column_int(st, 0); // 获取查询结果中的第一列，即账号总数
        }
        sqlite3_finalize(st); // 释放预编译 SQL 语句的句柄
    }
    // 打日志：用户存储已就绪，显示 SQLite 版本和账号总数
    LOGI << "用户存储 " << m_storePath << " 已就绪（SQLite " << sqlite3_libversion()
         << "），共 " << total << " 个账号";
    return true;
}

// 注册新用户
bool UserAuth::registerUser(const std::string &user, const std::string &password, std::string &err)
{
    if (!validUserName(user))   // 验证用户名是否有效
    {
        err = "用户名需为 3~32 位字母、数字或下划线";
        return false;
    }
    if (!validPassword(password))   // 验证密码是否有效
    {
        err = "密码长度需为 6~64 位";
        return false;
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_db == nullptr)   // 如果数据库句柄为空，则说明用户存储未初始化
    {
        err = "用户存储未初始化";
        return false;
    }

    const std::string salt = randomHex(8);   // 生成随机盐值，长度为 8 字节
    const std::string hash = simpleHash(salt, password); // 计算密码的散列值

    // IMMEDIATE：开始时就拿写锁，避免升级锁时才发现冲突
    if (!exec("BEGIN IMMEDIATE"))
    {
        err = "用户存储写入失败";
        return false;
    }

    sqlite3_stmt *st = nullptr;   // 用于存储预编译 SQL 语句的句柄
    if (sqlite3_prepare_v2(m_db, 
                           "INSERT INTO user(username, salt, passwd) VALUES(?, ?, ?)",
                           -1, &st, nullptr) != SQLITE_OK)
                           // 如果预编译 SQL 语句失败
    {
        LOGE << "注册语句准备失败：" << sqlite3_errmsg(m_db);
        exec("ROLLBACK");
        err = "用户存储写入失败";
        return false;
    }

    // SQLITE_TRANSIENT：让 sqlite 把字符串复制一份，不然 bind 完临时串就没了
    sqlite3_bind_text(st, 1, user.c_str(), (int)user.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, salt.c_str(), (int)salt.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, hash.c_str(), (int)hash.size(), SQLITE_TRANSIENT);

    int rc = sqlite3_step(st);  // 执行预编译 SQL 语句
    sqlite3_finalize(st);  // 释放预编译 SQL 语句的句柄

    if (rc == SQLITE_CONSTRAINT) // 用户名已存在，违反 UNIQUE 约束
    {
        exec("ROLLBACK");
        err = "用户名已被占用";
        return false;
    }
    if (rc != SQLITE_DONE) // 执行预编译 SQL 语句失败
    {
        LOGE << "注册写入失败：" << sqlite3_errmsg(m_db);
        exec("ROLLBACK");
        err = "用户存储写入失败";
        return false;
    }

    if (!exec("COMMIT"))  // 提交事务失败
    {
        err = "用户存储写入失败";
        return false;
    }

    LOGI << "新用户注册成功：" << user;
    return true;
}
// 校验用户名与口令
bool UserAuth::checkUser(const std::string &user, const std::string &password, std::string &err)
{
    if (user.empty() || password.empty()) // 如果用户名或密码为空
    {
        err = "用户名或密码为空";
        return false;
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_db == nullptr) // 如果数据库句柄为空，则说明用户存储未初始化
    {
        err = "用户存储未初始化";
        return false;
    }

    sqlite3_stmt *st = nullptr;   // 用于存储预编译 SQL 语句的句柄
    if (sqlite3_prepare_v2(m_db,
                           "SELECT salt, passwd FROM user WHERE username = ?",
                           -1, &st, nullptr) != SQLITE_OK)
    {
        // 预编译 SQL 语句失败
        LOGE << "登录查询准备失败：" << sqlite3_errmsg(m_db);
        err = "用户名或密码不正确";
        return false;
    }
    // SQLITE_TRANSIENT：让 sqlite 把字符串复制一份，不然 bind 完临时串就没了
    sqlite3_bind_text(st, 1, user.c_str(), (int)user.size(), SQLITE_TRANSIENT);
    // 执行预编译 SQL 语句，获取查询结果
    int rc = sqlite3_step(st);
    if (rc != SQLITE_ROW)
    {
        sqlite3_finalize(st);
        // 用户不存在与口令错误返回同样提示，避免被用来枚举账号
        err = "用户名或密码不正确";
        return false;
    }
    // 获取查询结果中的盐值和散列值
    const unsigned char *saltText = sqlite3_column_text(st, 0);
    const unsigned char *passText = sqlite3_column_text(st, 1);
    // sqlite3_finalize(st); // 释放预编译 SQL 语句的句柄
    std::string salt = (saltText != nullptr) ? (const char *)saltText : "";
    std::string stored = (passText != nullptr) ? (const char *)passText : "";
    sqlite3_finalize(st);
    // 校验口令是否正确

    if (salt.empty() || stored.empty()) // 如果盐值或散列值为空，说明用户不存在或数据异常
    {
        err = "用户名或密码不正确";
        return false;
    }
    if (simpleHash(salt, password) != stored) // 如果计算出的散列值与存储的散列值不匹配，说明口令错误
    {
        err = "用户名或密码不正确";
        return false;
    }

    LOGI << "用户登录成功：" << user; // 打日志：用户登录成功
    return true;
}
