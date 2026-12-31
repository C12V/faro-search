CXX := g++
HAS_AVX2 := $(shell grep -m1 -qw avx2 /proc/cpuinfo 2>/dev/null && echo 1 || echo 0)
ifeq ($(HAS_AVX2),1)
AVX_FLAGS ?= -mavx2
else
AVX_FLAGS ?=
endif

BASE_FLAGS := -std=c++20 -O3 -Wall -Wextra -Wpedantic -pthread -Iinclude
CXXFLAGS := $(BASE_FLAGS) $(AVX_FLAGS)
SCALAR_FLAGS := $(BASE_FLAGS) -DNO_AVX2
LDFLAGS := -pthread

CORE_SRCS := src/crc.cpp src/deflate.cpp src/text_norm.cpp src/doc_extract.cpp \
             src/streamvbyte.cpp src/symspell.cpp src/bmw_index.cpp \
             src/storage.cpp src/hybrid_ranker.cpp src/http_server.cpp
CORE_OBJS := $(patsubst src/%.cpp,build/%.o,$(CORE_SRCS))
CORE_SCALAR_OBJS := $(patsubst src/%.cpp,build/scalar_%.o,$(CORE_SRCS))

CLI_BIN := build/faro
TEST_BIN := build/test_faro
TEST_SCALAR_BIN := build/test_faro_scalar

.PHONY: all test test-scalar bench clean

all: $(CLI_BIN)

$(CLI_BIN): $(CORE_OBJS) build/main.o
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDFLAGS)

build/%.o: src/%.cpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

build/scalar_%.o: src/%.cpp
	@mkdir -p build
	$(CXX) $(SCALAR_FLAGS) -c -o $@ $<

$(TEST_BIN): $(CORE_OBJS) build/test_faro.o
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDFLAGS)

$(TEST_SCALAR_BIN): $(CORE_SCALAR_OBJS) build/scalar_test_faro.o
	@mkdir -p build
	$(CXX) $(SCALAR_FLAGS) -o $@ $^ $(LDFLAGS)

build/test_faro.o: tests/test_faro.cpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

build/scalar_test_faro.o: tests/test_faro.cpp
	@mkdir -p build
	$(CXX) $(SCALAR_FLAGS) -c -o $@ $<

test: $(TEST_BIN)
	./$(TEST_BIN)

test-scalar: $(TEST_SCALAR_BIN)
	./$(TEST_SCALAR_BIN)

bench: $(CLI_BIN)
	./$(CLI_BIN) bench --docs 10000

clean:
	rm -rf build
