CXX      := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -Iinclude -DHAVE_LIBJPEG=1
LDFLAGS  := -pthread -lsqlite3 -ljpeg
SRCS     := src/main.cpp src/protocol.cpp src/db_writer.cpp src/s05_verify.cpp src/s06_verify.cpp src/serial_ingest.cpp src/storage_sqlite.cpp src/v4l2_camera.cpp src/v4l2_ring_buffer.cpp src/camera_service.cpp src/event_exporter.cpp src/epoll_reactor.cpp

ifeq ($(JPEG),1)
    CXXFLAGS += -DHAVE_LIBJPEG=1
    LDFLAGS  += -ljpeg
endif

ifeq ($(ASAN),1)
    CXXFLAGS += -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
    LDFLAGS  += -fsanitize=address,undefined
    OBJDIR   := build/obj_asan
    TARGET   := build/edge_recorder_asan
else
    CXXFLAGS += -O2
    OBJDIR   := build/obj_rel
    TARGET   := build/edge_recorder
endif

OBJS := $(patsubst src/%.cpp,$(OBJDIR)/%.o,$(SRCS))

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p build
	$(CXX) $(OBJS) -o $(TARGET) $(LDFLAGS)

$(OBJDIR)/%.o: src/%.cpp
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf build

.PHONY: all clean
