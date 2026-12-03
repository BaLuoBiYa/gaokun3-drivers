CC      := gcc
CXX     := g++
CFLAGS  := -O2 -Wall -Wextra -I.
CXXFLAGS := -O2 -std=c++17 -Wall -Wextra -I. -Icompat $(shell pkg-config --cflags libcrypto libsystemd)
LDFLAGS := $(shell pkg-config --libs libcrypto) -lm -lpthread
SD_LIBS := $(shell pkg-config --libs libsystemd)

CORE_OBJS := gaokun3-matcher.o Core.o Transport.o

.PHONY: all clean

all: gk3-fp-test gk3-fprintd

gaokun3-matcher.o: gaokun3-matcher.c gaokun3-matcher.h
	$(CC) $(CFLAGS) -c $< -o $@

Core.o: Core.cpp Core.h gaokun3-matcher.h compat/android-base/logging.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

Transport.o: Transport.cpp Transport.h Core.h gaokun3_fpcmd.h compat/android-base/logging.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

gk3-fp-test: gk3_fp_test.cpp $(CORE_OBJS)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

gk3-fprintd: gk3_fprintd.cpp $(CORE_OBJS)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(SD_LIBS)

clean:
	rm -f *.o gk3-fp-test gk3-fprintd
