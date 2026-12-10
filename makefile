CXX      ?= g++
CXXFLAGS ?= -std=c++17 -g -Wall
TARGET   := main
SRCS     := main.cpp ./fileserver/fileserver.cpp ./threadpool/theradpool.cpp ./event/myevent.cpp ./utils/utils.cpp



all: $(TARGET)
fileserver: $(TARGET)

$(TARGET): $(SRCS)
	$(CXX) $(CXXFLAGS) $^ -lpthread -o $@

clean:
	rm -f $(TARGET)

.PHONY: all fileserver clean
