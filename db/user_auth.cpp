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

UserAuth &UserAuth::instance()
{
    static UserAuth inst;
    return inst;
}

UserAuth::UserAuth() : m_db(nullptr)
{
}

UserAuth::~UserAuth()
{
    close();
}

void UserAuth::close()
{
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_db != nullptr)
    {
        sqlite3_close(m_db);
        m_db = nullptr;
    }
}

bool UserAuth::exec(const char *sql)
{
    char *errMsg = nullptr;
    if (sqlite3_exec(m_db, sql, nullptr, nullptr, &errMsg) != SQLITE_OK)
    {
        LOGE << "SQLite 执行失败：" << sql << " → "
             << (errMsg != nullptr ? errMsg : "未知错误");
        if (errMsg != nullptr)
        {
            sqlite3_free(errMsg);
        }
        return false;
    }
    return true;
}

bool UserAuth::validUserName(const std::string &user)
{
    if (user.size() < 3 || user.size() > 32)
    {
        return false;
    }
    for (size_t i = 0; i < user.size(); ++i)
    {
        char c = user[i];
        if (!std::isalnum((unsigned char)c) && c != '_')
        {
            return false;
        }
    }
    return true;
}

bool UserAuth::validPassword(const std::string &password)
{
    return password.size() >= 6 && password.size() <= 64;
}

bool UserAuth::init(const std::string &storePath)
{
    std::lock_guard<std::mutex> lk(m_mutex);

    // 允许重复 init：先关掉旧句柄，避免句柄泄漏
    if (m_db != nullptr)
    {
        sqlite3_close(m_db);
        m_db = nullptr;
    }

    m_storePath = storePath;

    int rc = sqlite3_open_v2(storePath.c_str(), &m_db,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                             nullptr);
    if (rc != SQLITE_OK)
    {
        LOGE << "用户存储打开失败：" << storePath << " → "
             << (m_db != nullptr ? sqlite3_errmsg(m_db) : "无法创建句柄");
        if (m_db != nullptr)
        {
            sqlite3_close(m_db);
            m_db = nullptr;
        }
        return false;
    }

    // WAL：读写不互斥，多个进程可以同时读
    // synchronous=NORMAL：WAL 下掉电最多丢最后一个事务，比 FULL 快一个量级
    // busy_timeout：撞锁时等 3 秒再报错，而不是立刻 SQLITE_BUSY
    if (!exec("PRAGMA journal_mode=WAL"))
    {
        return false;
    }
    if (!exec("PRAGMA synchronous=NORMAL"))
    {
        return false;
    }
    if (!exec("PRAGMA busy_timeout=3000"))
    {
        return false;
    }
    if (!exec(kSchema))
    {
        return false;
    }

    // 账号总数只用来打一行日志，失败不影响使用
    int total = 0;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM user", -1, &st, nullptr) == SQLITE_OK)
    {
        if (sqlite3_step(st) == SQLITE_ROW)
        {
            total = sqlite3_column_int(st, 0);
        }
        sqlite3_finalize(st);
    }

    LOGI << "用户存储 " << m_storePath << " 已就绪（SQLite " << sqlite3_libversion()
         << "），共 " << total << " 个账号";
    return true;
}

bool UserAuth::registerUser(const std::string &user, const std::string &password, std::string &err)
{
    if (!validUserName(user))
    {
        err = "用户名需为 3~32 位字母、数字或下划线";
        return false;
    }
    if (!validPassword(password))
    {
        err = "密码长度需为 6~64 位";
        return false;
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_db == nullptr)
    {
        err = "用户存储未初始化";
        return false;
    }

    const std::string salt = randomHex(8);
    const std::string hash = simpleHash(salt, password);

    // IMMEDIATE：开始时就拿写锁，避免升级锁时才发现冲突
    if (!exec("BEGIN IMMEDIATE"))
    {
        err = "用户存储写入失败";
        return false;
    }

    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(m_db,
                           "INSERT INTO user(username, salt, passwd) VALUES(?, ?, ?)",
                           -1, &st, nullptr) != SQLITE_OK)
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

    int rc = sqlite3_step(st);
    sqlite3_finalize(st);

    if (rc == SQLITE_CONSTRAINT)
    {
        exec("ROLLBACK");
        err = "用户名已被占用";
        return false;
    }
    if (rc != SQLITE_DONE)
    {
        LOGE << "注册写入失败：" << sqlite3_errmsg(m_db);
        exec("ROLLBACK");
        err = "用户存储写入失败";
        return false;
    }

    if (!exec("COMMIT"))
    {
        err = "用户存储写入失败";
        return false;
    }

    LOGI << "新用户注册成功：" << user;
    return true;
}

bool UserAuth::checkUser(const std::string &user, const std::string &password, std::string &err)
{
    if (user.empty() || password.empty())
    {
        err = "用户名或密码为空";
        return false;
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_db == nullptr)
    {
        err = "用户存储未初始化";
        return false;
    }

    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(m_db,
                           "SELECT salt, passwd FROM user WHERE username = ?",
                           -1, &st, nullptr) != SQLITE_OK)
    {
        LOGE << "登录查询准备失败：" << sqlite3_errmsg(m_db);
        err = "用户名或密码不正确";
        return false;
    }

    sqlite3_bind_text(st, 1, user.c_str(), (int)user.size(), SQLITE_TRANSIENT);

    int rc = sqlite3_step(st);
    if (rc != SQLITE_ROW)
    {
        sqlite3_finalize(st);
        // 用户不存在与口令错误返回同样提示，避免被用来枚举账号
        err = "用户名或密码不正确";
        return false;
    }

    const unsigned char *saltText = sqlite3_column_text(st, 0);
    const unsigned char *passText = sqlite3_column_text(st, 1);
    std::string salt = (saltText != nullptr) ? (const char *)saltText : "";
    std::string stored = (passText != nullptr) ? (const char *)passText : "";
    sqlite3_finalize(st);

    if (salt.empty() || stored.empty())
    {
        err = "用户名或密码不正确";
        return false;
    }
    if (simpleHash(salt, password) != stored)
    {
        err = "用户名或密码不正确";
        return false;
    }

    LOGI << "用户登录成功：" << user;
    return true;
}
