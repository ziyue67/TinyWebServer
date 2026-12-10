#include "log.h"

#include <ctime>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <sys/stat.h>
#include <sys/types.h>
#include <iostream>

Log &Log::instance()
{
    // TODO: 在此处插入 return 语句
}

bool Log::init(const string &basePath, LogLevel, bool async, size_t queueSize, long maxLines)
{
    return false;
}

void Log::attachToStdStreams()
{
}

void Log::detachFromStdStreams()
{
}

void Log::write(LogLevel level, const char *msg)
{
}

void Log::flush()
{
}

void Log::shutdown()
{
}

bool Log::rotateIfNeededLocked()
{
    return false;
}

bool Log::openFileLocked(bool appendDateSuffix)
{
    return false;
}

void Log::asyncWorker()
{
}

void Log::writeToFIleLocker(const string &msg)
{
}
