CXX       := g++
CXXFLAGS  := -std=c++20 -Wall -Wextra -O2 -Iinclude
LDLIBS    := -lcrypto
SRC_DIR   := src
BUILD_DIR := build
TARGET    := ExpertRemote

SRCS := $(wildcard $(SRC_DIR)/*.cpp)
OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD_DIR)

# A simplified approach with "make test", if you want to test run your version
test:
	./exprem --port 8088 --device /dev/ttyUSB1 --listen 0.0.0.0

.PHONY: all clean

