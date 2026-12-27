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

CORE_SRCS := cpp/src/storage.cpp cpp/src/v4_storage.cpp cpp/src/http_io.cpp cpp/src/csv_io.cpp cpp/src/parquet_io.cpp cpp/src/json_io.cpp cpp/src/lakehouse_io.cpp cpp/src/parser.cpp cpp/src/planner.cpp \
	cpp/src/codegen_core.cpp cpp/src/codegen_expr.cpp cpp/src/codegen_join.cpp cpp/src/codegen_agg.cpp cpp/src/codegen_stage.cpp \
	cpp/src/runtime_catalog.cpp cpp/src/runtime_exec.cpp cpp/src/runtime_ddl.cpp cpp/src/runtime_dml.cpp cpp/src/runtime_eval.cpp
CLI_SRCS := $(CORE_SRCS) cpp/src/pgwire.cpp cpp/src/cli_main.cpp
LIB_SRCS := $(CORE_SRCS) cpp/src/capi.cpp
ADBC_SRCS := $(CORE_SRCS) cpp/src/capi.cpp cpp/src/adbc_driver.cpp

INC_FLAGS := -Icpp/include
WARN_FLAGS := -Wall -Wextra -Werror
HDR_DEPS := $(wildcard cpp/include/warpdb/*.hpp cpp/include/warpdb/*.h)

REL_CORE_OBJS := $(patsubst cpp/src/%.cpp,build/obj_rel/%.o,$(CORE_SRCS))
REL_CLI_OBJS := $(REL_CORE_OBJS) build/obj_rel/pgwire.o build/obj_rel/cli_main.o
REL_LIB_OBJS := $(REL_CORE_OBJS) build/obj_rel/capi.o
REL_ADBC_OBJS := $(REL_CORE_OBJS) build/obj_rel/capi.o build/obj_rel/adbc_driver.o

ASAN_CORE_OBJS := $(patsubst cpp/src/%.cpp,build/obj_asan/%.o,$(CORE_SRCS))
ASAN_CLI_OBJS := $(ASAN_CORE_OBJS) build/obj_asan/pgwire.o build/obj_asan/cli_main.o
ASAN_LIB_OBJS := $(ASAN_CORE_OBJS) build/obj_asan/capi.o
ASAN_ADBC_OBJS := $(ASAN_CORE_OBJS) build/obj_asan/capi.o build/obj_asan/adbc_driver.o

UBSAN_CORE_OBJS := $(patsubst cpp/src/%.cpp,build/obj_ubsan/%.o,$(CORE_SRCS))
UBSAN_CLI_OBJS := $(UBSAN_CORE_OBJS) build/obj_ubsan/pgwire.o build/obj_ubsan/cli_main.o
UBSAN_LIB_OBJS := $(UBSAN_CORE_OBJS) build/obj_ubsan/capi.o
UBSAN_ADBC_OBJS := $(UBSAN_CORE_OBJS) build/obj_ubsan/capi.o build/obj_ubsan/adbc_driver.o

.PHONY: all cli lib adbc asan ubsan perf-audit clean

all: cli lib adbc

build:
	mkdir -p build

build/obj_rel/%.o: cpp/src/%.cpp $(HDR_DEPS)
	@mkdir -p build/obj_rel
	$(CXX_SHARED) -std=c++23 -O3 -fPIC $(WARN_FLAGS) $(INC_FLAGS) -c $< -o $@

build/obj_asan/%.o: cpp/src/%.cpp $(HDR_DEPS)
	@mkdir -p build/obj_asan
	$(CXX_SHARED) -std=c++23 -O1 -g -fPIC -fno-omit-frame-pointer -fsanitize=address,undefined $(WARN_FLAGS) $(INC_FLAGS) -c $< -o $@

build/obj_ubsan/%.o: cpp/src/%.cpp $(HDR_DEPS)
	@mkdir -p build/obj_ubsan
	$(CXX_SHARED) -std=c++23 -O1 -g -fPIC -fno-omit-frame-pointer -fsanitize=undefined -fno-sanitize-recover=all $(WARN_FLAGS) $(INC_FLAGS) -c $< -o $@

ifeq ($(strip $(FTLC)),)
cli: $(REL_CLI_OBJS) | build
	@echo "info: ftlc not found; building build/warpdb with $(CXX_SHARED) -std=c++23 -O3"
	$(CXX_SHARED) -std=c++23 -O3 $(REL_CLI_OBJS) -o build/warpdb -pthread
else
cli: | build
	$(FTLC) -std=c++23 -O3 $(WARN_FLAGS) $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb
endif

perf-audit: build
	$(FTLC) -std=c++23 -O3 -Wperf $(INC_FLAGS) $(CLI_SRCS) -o build/warpdb.perf_tmp && rm -f build/warpdb.perf_tmp

lib: $(REL_LIB_OBJS) | build
	$(CXX_SHARED) -std=c++23 -O3 -fPIC $(SHARED_FLAGS) $(REL_LIB_OBJS) -o build/libwarpdb.$(LIB_EXT) -pthread

adbc: $(REL_ADBC_OBJS) | build
	$(CXX_SHARED) -std=c++23 -O3 -fPIC $(subst libwarpdb.dylib,libwarpdb_adbc.dylib,$(SHARED_FLAGS)) $(REL_ADBC_OBJS) -o build/libwarpdb_adbc.$(LIB_EXT) -pthread

asan: $(ASAN_CLI_OBJS) $(ASAN_LIB_OBJS) $(ASAN_ADBC_OBJS) | build
	$(CXX_SHARED) -std=c++23 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined $(ASAN_CLI_OBJS) -o build/warpdb_asan -pthread
	$(CXX_SHARED) -std=c++23 -O1 -g -fPIC -fno-omit-frame-pointer -fsanitize=address,undefined $(subst libwarpdb.dylib,libwarpdb_asan.dylib,$(SHARED_FLAGS)) $(ASAN_LIB_OBJS) -o build/libwarpdb_asan.$(LIB_EXT) -pthread
	$(CXX_SHARED) -std=c++23 -O1 -g -fPIC -fno-omit-frame-pointer -fsanitize=address,undefined $(subst libwarpdb.dylib,libwarpdb_adbc_asan.dylib,$(SHARED_FLAGS)) $(ASAN_ADBC_OBJS) -o build/libwarpdb_adbc_asan.$(LIB_EXT) -pthread

ubsan: $(UBSAN_CLI_OBJS) $(UBSAN_LIB_OBJS) $(UBSAN_ADBC_OBJS) | build
	$(CXX_SHARED) -std=c++23 -O1 -g -fno-omit-frame-pointer -fsanitize=undefined -fno-sanitize-recover=all $(UBSAN_CLI_OBJS) -o build/warpdb_ubsan -pthread
	$(CXX_SHARED) -std=c++23 -O1 -g -fPIC -fno-omit-frame-pointer -fsanitize=undefined -fno-sanitize-recover=all $(subst libwarpdb.dylib,libwarpdb_ubsan.dylib,$(SHARED_FLAGS)) $(UBSAN_LIB_OBJS) -o build/libwarpdb_ubsan.$(LIB_EXT) -pthread
	$(CXX_SHARED) -std=c++23 -O1 -g -fPIC -fno-omit-frame-pointer -fsanitize=undefined -fno-sanitize-recover=all $(subst libwarpdb.dylib,libwarpdb_adbc_ubsan.dylib,$(SHARED_FLAGS)) $(UBSAN_ADBC_OBJS) -o build/libwarpdb_adbc_ubsan.$(LIB_EXT) -pthread

clean:
	rm -rf build
