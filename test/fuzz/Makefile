# 独立 fuzz 构建 不碰主 CMake / build-asan / build-tsan
# 只编解析器纯字节单元 挂 libFuzzer + ASan + UBSan
# 用法:
#   make            # 编所有 fuzz 目标
#   make run-req    # 建目标并跑请求解析器 fuzz(用 seeds/ 起步)
#   make repro-req CRASH=path   # 拿崩溃样本单跑复现
#   make clean

# 强制 clang++:libFuzzer 是 clang 专属,gcc 的 -fsanitize=fuzzer 不认
CXX      := clang++
REPO     := ../..
GW       := $(REPO)/src/gateway
GWINC    := $(GW)/include
GWHTTP   := $(GW)/http
Boost_ROOT ?= $(HOME)/.local/boost-1.92.0

CXXFLAGS := -std=c++20 -g -O1 -fno-omit-frame-pointer \
            -fsanitize=fuzzer,address,undefined \
            -fsanitize-address-use-after-scope \
            -I$(GWHTTP) -I$(GWINC) -isystem "$(Boost_ROOT)/include"

# 纯协议编译单元，与产品使用同一个 Boost 前缀。
REQ_SRCS := fuzz_req_parser.cc \
            $(GWHTTP)/http_parse.cpp \
            $(GWHTTP)/http_msg.cpp \
            $(GWHTTP)/http_write.cpp
REQ_HDRS := $(GWHTTP)/http_parse.h $(GWHTTP)/http_msg.h $(GWHTTP)/http_write.h $(GWINC)/str.h

BINS := fuzz_req_parser

.PHONY: all clean run-req repro-req check-boost
all: $(BINS)

check-boost:
	@test -f "$(Boost_ROOT)/include/boost/beast/http/parser.hpp"
	@grep -Eq '^#define BOOST_VERSION 109200$$' "$(Boost_ROOT)/include/boost/version.hpp"

fuzz_req_parser: $(REQ_SRCS) $(REQ_HDRS) | check-boost
	$(CXX) $(CXXFLAGS) $(REQ_SRCS) -o $@

# 跑:优先用已积累的 corpus 目录 没有就用 seeds 起步 崩溃写到 crashes/
# artifact_prefix 末尾带 crash- 前缀:只让"崩溃"样本落进 crashes/,
# 不带斜杠结尾的目录会把 REDUCE 归约中间产物也倒进去,污染证据。
run-req: fuzz_req_parser
	@mkdir -p corpus crashes
	ASAN_OPTIONS=abort_on_error=1:detect_leaks=1 \
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
	./fuzz_req_parser -artifact_prefix=crashes/crash- \
	  -max_len=65536 -timeout=10 -rss_limit_mb=2048 \
	  corpus seeds

repro-req: fuzz_req_parser
	@test -n "$(CRASH)" || (echo "用法: make repro-req CRASH=crashes/crash-xxxx"; exit 1)
	ASAN_OPTIONS=abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
	./fuzz_req_parser "$(CRASH)"

clean:
	rm -f $(BINS)
