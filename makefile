# =============================================================
# WebFileServer 精简版构建脚本
#
#   make          构建
#   make -B       强制全量重编译
#   make clean    清理
# =============================================================

CXX      ?= g++
CXXFLAGS ?= -std=c++11 -g -O0 -Wall -pthread
LDLIBS   ?= -lpthread -lsqlite3

SRC = main.cpp \
      ./fileserver/fileserver.cpp \
      ./threadpool/threadpool.cpp \
      ./event/myevent.cpp \
      ./utils/utils.cpp \
      ./log/log.cpp \
      ./timer/lst_timer.cpp \
      ./http/http_util.cpp \
      ./http/mime.cpp \
      ./db/user_auth.cpp \
      ./upload/upload_session.cpp

OBJ    = $(SRC:.cpp=.o)
TARGET = main

all: $(TARGET)

$(TARGET): $(OBJ)
	$(CXX) $(OBJ) -o $@ $(LDLIBS)
	@echo "构建完成：$(TARGET)  客户端：make client"

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

# 客户端（独立可执行文件，不参与服务端构建）
#   dl_client  多线程分段下载
#   ul_client  断点续传上传（每片独立重试）
clients: client/dl_client.cpp client/upload_client.cpp
	$(CXX) $(CXXFLAGS) client/dl_client.cpp     -o dl_client -lpthread
	$(CXX) $(CXXFLAGS) client/upload_client.cpp -o ul_client -lpthread
	@echo "构建完成：dl_client / ul_client"

client: clients

# 兼容原项目的构建方式（build.sh 里调用的是 make fileserver）
fileserver: $(TARGET)

clean:
	rm -f $(OBJ) $(TARGET)

.PHONY: all fileserver clean
