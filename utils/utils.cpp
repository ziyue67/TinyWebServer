#include "utils.h"

// 生成格式化的日志头部信息
// 生成带时间戳和类型的日志头部
// logTYpe 日志类型表述字符串 init error info
// return 格式化字符串  例如20:37:20.01234 2025-05-24 [info]
string outHead(const string logType)
{
	// 获取系统时钟和日历时间
	auto now = chrono::system_clock::now();
	time_t tt = chrono::system_clock::to_time_t(now);
	auto time_tm = localtime(&tt); // 转换为本地时间结构体
	// 获取微秒级时间精度
	struct timeval time_usec;
	gettimeofday(&time_usec, NULL);
	// 格式化时间字符串（缓冲区初始化清零操作）
	// char strTime[32] = {0};
	// sprintf(strTime, sizeof(strTime), "%02d:%02d:%02d.%05ld %d-%02d-%02d",
	// 		time_tm->tm_hour, time_tm->tm_min, time_tm->tm_sec, (long)time_usec.tv_usec,
	// 		time_tm->tm_year + 1900, time_tm->tm_mon + 1, time_tm->tm_mday);
	char strTime[64] = {0};
	snprintf(strTime, sizeof(strTime), "%02d:%02d:%02d.%06ld %d-%02d-%02d",
			 time_tm->tm_hour, time_tm->tm_min, time_tm->tm_sec, (long)time_usec.tv_usec,
			 time_tm->tm_year + 1900, time_tm->tm_mon + 1, time_tm->tm_mday);

	string outStr;
	outStr += strTime; // 拼接时间部分

	// 追加日志类型标记
	if (logType == "init")
	{
		outStr += " [init]: ";
	}
	else if (logType == "error")
	{
		outStr += " [error]: ";
	}
	else
	{
		outStr += " [info]: ";
	}

	return outStr;
}
// 向epoll实例中添加要监控的文件描述符
int addWaitFd(int epollFd, int newFd, bool edgeTrigger, bool isOneshot)
{
	epoll_event event;
	event.data.fd = newFd; // 关联目标文件描述符
	// 基础事件类型可读
	event.events = EPOLLIN;
	if (edgeTrigger)
	{
		event.events |= EPOLLET; // 边缘触发模式
	}
	if (isOneshot)
	{
		event.events |= EPOLLONESHOT; // 一次性事件
	}
	// 执行epoll控制操作
	int ret = epoll_ctl(epollFd, EPOLL_CTL_ADD, newFd, &event);
	if (ret != 0)
	{
		// System prompt:Adding file descriptor failed,pelease recheck!
		cout << outHead("error") << "系统提示：添加文件描述符失败，请重新检查！" << endl;
		return -1;
	}
	return 0;
}
// 修改epoll中已经监控的文件描述符的事件
/*
技术要点：
默认监听的EPOLLIN可读事件；
通过位操作组合事件标志；
错误时调用outHead生成标准错误日志
*/
int modifyWaitFd(int epollFd, int modFd, bool edgeTrigger, bool restOneshot, bool addEpollout)
{

	epoll_event event;
	event.data.fd = modFd;
	// 保持原有输入事件监听
	event.events = EPOLLIN;
	// 按参数调整事件标志
	if (edgeTrigger)
	{
		event.events |= EPOLLET; // 添加边缘触发
	}
	if (restOneshot)
	{
		event.events |= EPOLLONESHOT; // 重置一次性标志
	}
	if (addEpollout)
	{
		event.events |= EPOLLOUT; // 添加输出事件监听
	}
	int ret = epoll_ctl(epollFd, EPOLL_CTL_MOD, modFd, &event);
	if (ret != 0)
	{
		cout << outHead("error") << "系统提示：修改文件描述符失败，请重新检查！" << endl;
		return -1;
	}
	return 0;
}
// 从epoll实例中删除监控的文件描述符
int deleteWaitFd(int epllFd, int deleteFd)
{
	int ret = epoll_ctl(epllFd, EPOLL_CTL_DEL, deleteFd, nullptr);
	if (ret != 0)
	{
		cout << outHead("error") << "系统提示：删除监听的文件描述符失败，请重新检查！" << endl;
		return -1;
	}
	return 0;
}
// 设文件描述符为非阻塞模式
/*
实现原理：
1：首先获取当前文件状态标志；
2：通过位或操作添加O_NONBLOCK标志；
3：不修改其他原有标示位
*/
int setNonBlocking(int fd)
{
	int oldFlag = fcntl(fd, F_GETFL);					// 获取当前标志
	int ret = fcntl(fd, F_SETFL, oldFlag | O_NONBLOCK); // 添加非阻塞标志
	if (ret != 0)
	{
		std::cout << outHead("error") << "系统提示：设置非阻塞模式失败，请重新检查！" << std::endl;
		return -1;
	}
	return 0;
}
