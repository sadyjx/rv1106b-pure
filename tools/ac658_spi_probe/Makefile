SDK := /home/yjx/rv1106b/rv1106_1103-sdk
CXX := $(SDK)/tools/linux/toolchain/arm-rockchip831-linux-uclibcgnueabihf/bin/arm-rockchip831-linux-uclibcgnueabihf-g++
ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
SRC := $(ROOT)/project/src
OUT ?= /tmp/ac658_spi_probe

CXXFLAGS := -std=c++17 -Os -Wall -Wextra -static -pthread -I$(SRC)

.PHONY: all clean

all: $(OUT)

$(OUT): main.cpp v2_cmd.cpp at_run.cpp http_run.cpp tcp_http_run.cpp mqtt_timing_run.cpp $(SRC)/ac658_v2.cpp $(SRC)/ac658_v2_link.cpp $(SRC)/ac658_at.cpp \
	$(SRC)/ac658_mqtt.cpp $(SRC)/ac658_http.cpp $(SRC)/ac658_frame.cpp $(SRC)/ac658_spi.cpp \
	$(SRC)/ac658_v2.hpp $(SRC)/ac658_v2_link.hpp $(SRC)/ac658_at.hpp $(SRC)/ac658_mqtt.hpp $(SRC)/ac658_http.hpp $(SRC)/ac658_frame.hpp $(SRC)/ac658_spi.hpp
	$(CXX) $(CXXFLAGS) -o $(OUT) main.cpp v2_cmd.cpp at_run.cpp http_run.cpp tcp_http_run.cpp mqtt_timing_run.cpp $(SRC)/ac658_v2.cpp $(SRC)/ac658_v2_link.cpp \
		$(SRC)/ac658_at.cpp $(SRC)/ac658_mqtt.cpp $(SRC)/ac658_http.cpp $(SRC)/ac658_frame.cpp $(SRC)/ac658_spi.cpp

clean:
	rm -f $(OUT)
