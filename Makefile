UNAME_S := $(shell uname -s)
FTLC ?= $(HOME)/.ftlc/bin/ftlc
ifeq ($(UNAME_S),Darwin)
  CXX_SHARED ?= clang++
  LIB_EXT := dylib
  SHARED_FLAGS := -dynamiclib -install_name @rpath/libwarpdb.dylib
else
  CXX_SHARED ?= g++
  LIB_EXT := so
  SHARED_FLAGS := -shared
endif

CORE_SRCS := cpp/src/storage.cpp cpp/src/v4_storage.cpp cpp/src/http_io.cpp cpp/src/csv_io.cpp cpp/src/parquet_io.cpp cpp/src/json_io.cpp cpp/src/parser.cpp cpp/src/planner.cpp \
	cpp/src/codegen_core.cpp cpp/src/codegen_expr.cpp cpp/src/codegen_join.cpp cpp/src/codegen_agg.cpp cpp/src/codegen_stage.cpp \
	cpp/src/runtime_catalog.cpp cpp/src/runtime_exec.cpp cpp/src/runtime_fastpath.cpp
CLI_SRCS := $(CORE_SRCS) cpp/src/pgwire.cpp cpp/src/cli_main.cpp
LIB_SRCS := $(CORE_SRCS) cpp/src/capi.cpp

INC_FLAGS := -Icpp/include
WARN_FLAGS := -Wall -Wextra -Werror

.PHONY: all cli lib perf-audit clean

all: cli lib

build:
	mkdir -p build

cli: build
	$(FTLC) -std=c++23 -O3 $(WARN_FLAGS) $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb

perf-audit: build
	$(FTLC) -std=c++23 -O3 -Wperf $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb.perf_tmp && rm -f build/warpdb.perf_tmp

lib: build
	$(CXX_SHARED) -std=c++23 -O3 -fPIC $(WARN_FLAGS) $(INC_FLAGS) $(SHARED_FLAGS) $(LIB_SRCS) -o build/libwarpdb.$(LIB_EXT) -pthread

clean:
	rm -rf build
