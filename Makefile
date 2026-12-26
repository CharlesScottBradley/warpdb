UNAME_S := $(shell uname -s)
FTLC ?= $(shell if [ -x "$(HOME)/.ftlc/bin/ftlc" ]; then echo "$(HOME)/.ftlc/bin/ftlc"; elif command -v ftlc >/dev/null 2>&1; then command -v ftlc; fi)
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

.PHONY: all cli lib asan ubsan perf-audit clean

all: cli lib

build:
	mkdir -p build

cli: build
	@if [ -n "$(FTLC)" ] && [ -x "$(FTLC)" ]; then \
		echo "$(FTLC) -std=c++23 -O3 $(WARN_FLAGS) $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb"; \
		$(FTLC) -std=c++23 -O3 $(WARN_FLAGS) $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb; \
	else \
		echo "info: ftlc not found; building build/warpdb with $(CXX_SHARED) -std=c++23 -O3"; \
		$(CXX_SHARED) -std=c++23 -O3 $(WARN_FLAGS) $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb -pthread; \
	fi

perf-audit: build
	$(FTLC) -std=c++23 -O3 -Wperf $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb.perf_tmp && rm -f build/warpdb.perf_tmp

lib: build
	$(CXX_SHARED) -std=c++23 -O3 -fPIC $(WARN_FLAGS) $(INC_FLAGS) $(SHARED_FLAGS) $(LIB_SRCS) -o build/libwarpdb.$(LIB_EXT) -pthread

asan: build
	$(CXX_SHARED) -std=c++23 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined $(WARN_FLAGS) $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb_asan -pthread
	$(CXX_SHARED) -std=c++23 -O1 -g -fPIC -fno-omit-frame-pointer -fsanitize=address,undefined $(WARN_FLAGS) $(INC_FLAGS) $(SHARED_FLAGS) $(LIB_SRCS) -o build/libwarpdb_asan.$(LIB_EXT) -pthread

ubsan: build
	$(CXX_SHARED) -std=c++23 -O1 -g -fno-omit-frame-pointer -fsanitize=undefined -fno-sanitize-recover=all $(WARN_FLAGS) $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb_ubsan -pthread
	$(CXX_SHARED) -std=c++23 -O1 -g -fPIC -fno-omit-frame-pointer -fsanitize=undefined -fno-sanitize-recover=all $(WARN_FLAGS) $(INC_FLAGS) $(SHARED_FLAGS) $(LIB_SRCS) -o build/libwarpdb_ubsan.$(LIB_EXT) -pthread

clean:
	rm -rf build
