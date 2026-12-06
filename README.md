# TinyWebServer

基于 `epoll` 的高并发 Web 文件服务器，Linux / C++17。

## 目录结构

| 目录 | 职责 |
| --- | --- |
| `event/` | epoll 事件循环、I/O 多路复用 |
| `filedir/` | 文件目录遍历与路径解析 |
| `fileserver/` | 服务器主体、连接生命周期 |
| `html/` | 静态页面资源 |
| `images/` | 图片资源 |
| `message/` | 请求解析与响应封装 |
| `threadpool/` | 线程池 |
| `utils/` | 通用工具：日志、时间格式化等 |

## 构建

> 项目依赖 Linux 专有的 `<sys/epoll.h>`，**无法在 Windows 上编译**。

```bash
g++ -std=c++17 -O2 -pthread -o server $(find . -name '*.cpp' -not -path './build/*')
```

或使用 CMake（待补充 `CMakeLists.txt`）。

## 开发环境

- 语言标准：C++17
- 目标平台：Linux x86_64
- 编辑器：Visual Studio Code（IntelliSense）或 Visual Studio 2026（仓库内已含 `.sln` / `.vcxproj`）
- Windows 下开发建议使用 WSL2 或 Remote-SSH，直接在 Linux 侧编译调试

## 进度

工程骨架阶段，各模块实现待补充。
