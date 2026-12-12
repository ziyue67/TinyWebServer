#include "user_auth.h"

#include <fstream>
#include <sstream>
#include <cstdio>
#include <cctype>

#include "../log/log.h"
#include "../utils/hash.h"

UserAuth &UserAuth::instance()
{
    static UserAuth inst;
    return inst;
}



UserAuth::UserAuth() {}

bool UserAuth::validUserName(const string &user)
{
    if (user.size() < 3 || user.size() > 32)
        return false;
    for (size_t i = 0; i < user.size(); i++)
    {
        char c = user[i];
        if (!std::isalnum((unsigned char)c) && c != '_')
        {
            return false;
        }
    }
    return true;
}

bool UserAuth::validPassword(const string &password)
{
    return password.size()>=6 && password.size()<=64;
}

bool UserAuth::init(const string &storePath)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_storePath = storePath;
    if(!loadLocked()){
        // 首次启动时文件还不存在，属于正常情况，直接建空存储
        m_users.clear();
        return saveLocked();
    }
    LOGI << "用户存储 " << m_storePath << " 已加载，共 " << m_users.size() << " 个账号";
    // 加载成功必须返回 true：原来写成 false，以后谁按返回值判断初始化是否成功都会误判
    return true;
}

bool UserAuth::loadLocked()
{
    std::ifstream ifs(m_storePath.c_str());
    if(!ifs.is_open()){
        return false;
    }
    m_users.clear();
    string line;
    while(getline(ifs,line)){
        if(!line.empty() &&line[line.size()-1]=='\r'){
            line.pop_back();
        }
        // 按本地参考版：跳过 # 开头的注释行。
        // 存储文件第一行是 "# 用户名\t盐\t口令散列"，不跳过会被当成一条账号解析出来
        if(line.empty() || line[0] == '#'){
            continue;
        }

        istringstream iss(line);
        string user,salt,hash;
        if (!std::getline(iss, user, '\t') ||
            !std::getline(iss, salt, '\t') ||
            !std::getline(iss, hash, '\t'))
        {
            continue;
        }
        if(user.empty() || salt.empty() || hash.empty()){
            continue;
        }
        Record rec;
        rec.salt = salt;
        rec.hash = hash;
        m_users[user] = rec;
    }
    return true;
}

bool UserAuth::saveLocked()
{
    // 先写临时文件再改名，避免写到一半进程被杀导致存储损坏
    string tmpPath = m_storePath + ".tmp";
    ofstream ofs(tmpPath.c_str(), ios::out | ios::trunc);
    if(!ofs.is_open()){
        LOGE << "用户存储写入失败，无法打开 " << tmpPath;
        return false;
    }
    ofs << "# 用户名\t盐\t口令散列\n";
    for (auto it = m_users.begin(); it != m_users.end(); ++it)
    {
        ofs << it->first << '\t' << it->second.salt << '\t' << it->second.hash << '\n';
    }
    ofs.close();
    if(rename(tmpPath.c_str(), m_storePath.c_str()) != 0){
        LOGE << "用户存储写入失败，改名未成功：" << m_storePath;
        remove(tmpPath.c_str());
        return false;
    }
    return true;
}
bool UserAuth::registerUser(const string &user, const string &password, string &err)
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
    if(m_users.find(user) != m_users.end()){
        err = "用户名已存在";
        return false;
    }
    Record rec;
    rec.salt = randomHex(8);
    rec.hash = simpleHash(rec.salt, password);
    m_users[user] = rec;
    if(!saveLocked()){
        m_users.erase(user); // 落盘失败要回滚内存，保持两边一致
        err= "用户存储写入失败";
        return false;
    }
    LOGI << "新用户注册成功：" << user;
    return true;
}

bool UserAuth::checkUser(const string &user, const string &password, string &err)
{
    if (user.empty() || password.empty())
    {
        err = "用户名或密码为空";
        return false;
    }
    std::lock_guard<std::mutex> lk(m_mutex);
    auto it = m_users.find(user);
    if (it == m_users.end())
    {
        // 用户不存在与口令错误返回同样提示，避免被用来枚举账号
        err = "用户名或密码不正确";
        return false;
    }
    if (simpleHash(it->second.salt, password) != it->second.hash)
    {
        err = "用户名或密码不正确";
        return false;
    }
    LOGI << "用户登录成功：" << user;
    return true;
}
