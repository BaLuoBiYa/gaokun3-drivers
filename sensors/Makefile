CXX ?= g++
PROTOC ?= protoc
CXXFLAGS := -O2 -std=c++17 -Wall -Wextra $(shell pkg-config --cflags protobuf)
LDFLAGS := $(shell pkg-config --libs protobuf)
PROXY_CXXFLAGS := $(CXXFLAGS) $(shell pkg-config --cflags libsystemd)
PROXY_LDFLAGS := $(LDFLAGS) $(shell pkg-config --libs libsystemd) -lm

PROTOS := ssc-common.proto ssc-sensor-suid.proto ssc-sensor-accelerometer.proto
PB_SRCS := $(PROTOS:.proto=.pb.cc)
PB_HDRS := $(PROTOS:.proto=.pb.h)
PB_OBJS := $(PB_SRCS:.cc=.o)

all: ssc_test gk3-sensor-proxy

%.pb.cc %.pb.h: %.proto
	$(PROTOC) --cpp_out=. $<

%.o: %.cc $(PB_HDRS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

ssc_client.o: ssc_client.cpp ssc_client.h $(PB_HDRS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

ssc_test.o: ssc_test.cpp ssc_client.h $(PB_HDRS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

gk3_sensor_proxy.o: gk3_sensor_proxy.cpp ssc_client.h $(PB_HDRS)
	$(CXX) $(PROXY_CXXFLAGS) -c $< -o $@

ssc_test: $(PB_OBJS) ssc_client.o ssc_test.o
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

gk3-sensor-proxy: $(PB_OBJS) ssc_client.o gk3_sensor_proxy.o
	$(CXX) $(PROXY_CXXFLAGS) $^ -o $@ $(PROXY_LDFLAGS)

install: gk3-sensor-proxy ssc_test
	install -Dm755 gk3-sensor-proxy /usr/local/bin/gk3-sensor-proxy
	install -Dm755 ssc_test /usr/local/bin/gk3-ssc-test

clean:
	rm -f ssc_test gk3-sensor-proxy *.o *.pb.cc *.pb.h

.PHONY: all install clean
