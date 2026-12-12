SRCS     := main.cpp ./fileserver/fileserver.cpp ./threadpool/theradpool.cpp ./event/myevent.cpp ./utils/utils.cpp \
            ./timer/lst_timer.cpp ./db/user_auth.cpp ./upload/upload_session.cpp ./log/log.cpp


all: $(TARGET)
fileserver: $(TARGET)

$(TARGET): $(SRCS)
	$(CXX) $(CXXFLAGS) $^ -lpthread -o $@

clean:
	rm -f $(TARGET)

.PHONY: all fileserver clean
