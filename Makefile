# mochijitty - build the C core, the native driver and the tests.
# Windows (MinGW gcc) is the primary host; any C99 compiler with
# LoadLibrary (Windows) or dlopen (ELF/Mach-O) works.

# The sandbox exports CC=cc but only gcc exists: keep an explicit CC only
# when it actually resolves, otherwise fall back to gcc.
CC ?= gcc
ifeq ($(shell command -v $(firstword $(CC)) >/dev/null 2>&1; echo $$?),1)
  CC := gcc
endif

CFLAGS  ?= -O2 -g -Wall -Wextra -std=c99 -fno-omit-frame-pointer
CPPFLAGS += -Iinclude -Isrc
LDFLAGS ?=
LDLIBS   =
UNAME_S := $(shell uname -s 2>/dev/null)
ifeq ($(OS),Windows_NT)
  EXE := .exe
  LDLIBS += -lpsapi
  MAILARD_DIR ?= E:/bcf/cmochicode-aot/src/mailard
  ENGINE_DIR  ?= E:/bcf/mochiberry
  SYS_LIBS     = -lpthread -lkernel32 -luser32 -lgdi32 -lwinspool -lshell32 -lole32 -loleaut32 -luuid -lcomdlg32 -ladvapi32 -lpsapi
else
  EXE :=
  CFLAGS += -pthread
  LDLIBS += -pthread
  ifneq ($(UNAME_S),Darwin)
    LDLIBS += -ldl
  endif
  MAILARD_DIR ?= ../cmochicode-aot/src/mailard
  ENGINE_DIR  ?= ../libmochiberry
  SYS_LIBS     = -lpthread -lm
endif

MAILARD_SRC :=
MAILARD_INC :=
ifneq ($(wildcard $(MAILARD_DIR)/mailard.c),)
  MAILARD_SRC := src/mj_mailard.c
  MAILARD_INC := -DMJ_WITH_MAILARD -I$(MAILARD_DIR)
  MAILARD_LINK := $(MAILARD_DIR)/mailard.c
  MAILARD_TEST := bin/mailard_test$(EXE)
  MAILARD_RUN := ./bin/mailard_test$(EXE)
else
  MAILARD_TEST :=
  MAILARD_RUN := @echo "mailard not present ($(MAILARD_DIR)): mailard_test skipped"
endif

CORE_SRC := src/mbcd.c src/mj_slice.c src/mj_emit_c99.c src/mj_load.c \
            src/mj_cache.c src/mj_engine.c src/mj_llvm.c $(MAILARD_SRC)
CORE_OBJ := $(CORE_SRC:.c=.o)

.PHONY: all lib test bench js armtest integration hot-test clean

ENGINE_BUILD ?= $(ENGINE_DIR)/build

all: lib bin/mochijitty_native$(EXE)

lib: bin/libmochijitty.a

bin/libmochijitty.a: $(CORE_OBJ) | bin
	ar rcs $@ $(CORE_OBJ)

src/%.o: src/%.c $(wildcard include/*.h src/*.h) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) $(MAILARD_INC) -c $< -o $@

bin:
	mkdir -p bin

bin/mochijitty_native$(EXE): src/mj_cli.c $(CORE_OBJ) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) $(MAILARD_INC) $^ $(MAILARD_LINK) $(LDFLAGS) $(LDLIBS) -o $@

test: bin/mbcd_selftest$(EXE) bin/slice_test$(EXE) bin/emit_test$(EXE) bin/cache_test$(EXE) bin/share_test$(EXE) \
      $(MAILARD_TEST) bin/raw_test$(EXE) bin/ptr_test$(EXE) \
      bin/tier_test$(EXE) bin/storage_test$(EXE) bin/tier0_test$(EXE) \
      bin/llvm_selftest$(EXE) bin/mochijitty_native$(EXE)
	./bin/mbcd_selftest$(EXE)
	./bin/slice_test$(EXE)
	./bin/emit_test$(EXE)
	$(MAILARD_RUN)
	./bin/raw_test$(EXE)
	./bin/cache_test$(EXE)
	./bin/ptr_test$(EXE)
	./bin/tier_test$(EXE)
	./bin/storage_test$(EXE)
	./bin/tier0_test$(EXE)
	./bin/llvm_selftest$(EXE)
	@command -v node >/dev/null 2>&1 && node test/js_selftest.js || echo "node not found: JS tests skipped"
	@command -v node >/dev/null 2>&1 && node test/cross_selftest.js || echo "node not found: cross tests skipped"
	@command -v node >/dev/null 2>&1 && node test/shared_selftest.js || echo "node not found: shared tests skipped"

# Hot test: a dictionary baked by mochibake (JS) consumed by the C engine.
hot-test: bin/cache_test$(EXE) bin/share_test$(EXE)
	node script/cli.js bake --src test/hot_loop.js --tier 3 --block 1 --shared --out bin/MochiJitty-x86_64.mbcd
	./bin/cache_test$(EXE) bin/MochiJitty-x86_64.mbcd

bench: bin/bench_1m$(EXE)
	./bin/bench_1m$(EXE)

js:
	node script/cli.js --help

# Phase-2 migration check: libmochiberry asks mochijitty for the block
# through mbjs_jit_set_external(). Needs the engine built in $(ENGINE_BUILD).
armtest:
	node script/arm_device_test.js

integration: bin/mbjs_external_test$(EXE)
	./bin/mbjs_external_test$(EXE)

bin/mbjs_external_test$(EXE): integration/mbjs_external_test.c bin/libmochijitty.a | bin
	$(CC) $(CFLAGS) -I$(ENGINE_DIR) $(CPPFLAGS) $^ 	  -L$(ENGINE_BUILD) -lmbjs -lmbjs-libc $(SYS_LIBS) -o $@

bin/mbcd_selftest$(EXE): test/mbcd_selftest.c src/mbcd.o | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

bin/slice_test$(EXE): test/slice_test.c src/mj_slice.o | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

bin/emit_test$(EXE): test/emit_test.c src/mj_emit_c99.o src/mj_load.o | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

bin/raw_test$(EXE): test/raw_test.c src/mj_load.o | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

bin/ptr_test$(EXE): test/ptr_test.c $(CORE_OBJ) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc $(MAILARD_INC) $^ $(MAILARD_LINK) $(LDFLAGS) $(LDLIBS) -o $@
bin/cache_test$(EXE): test/cache_test.c $(CORE_OBJ) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc $(MAILARD_INC) $^ $(MAILARD_LINK) $(LDFLAGS) $(LDLIBS) -o $@

bin/share_test$(EXE): test/share_test.c $(CORE_OBJ) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc $(MAILARD_INC) $^ $(MAILARD_LINK) $(LDFLAGS) $(LDLIBS) -o $@

# The tier table must be behaviour: distinct policies, gaps rejected.
bin/tier_test$(EXE): test/tier_test.c $(CORE_OBJ) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc $(MAILARD_INC) $^ $(MAILARD_LINK) $(LDFLAGS) $(LDLIBS) -o $@

# Internal tiers (0/1/1.5) stay in RAM; external tiers persist to .mbcd.
bin/storage_test$(EXE): test/storage_test.c $(CORE_OBJ) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc $(MAILARD_INC) $^ $(MAILARD_LINK) $(LDFLAGS) $(LDLIBS) -o $@

# Tier 0 must execute without a compiler and agree with the compiled tier.
bin/tier0_test$(EXE): test/tier0_test.c $(CORE_OBJ) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc $(MAILARD_INC) $^ $(MAILARD_LINK) $(LDFLAGS) $(LDLIBS) -o $@

# LLVM-ORC JIT for the MochiLLVM tier. Runs only when the host can load
# LLVM-C.dll; otherwise prints SKIP and exits 0.
bin/llvm_selftest$(EXE): test/llvm_selftest.c $(CORE_OBJ) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc $(MAILARD_INC) $^ $(MAILARD_LINK) $(LDFLAGS) $(LDLIBS) -o $@

bin/mailard_test$(EXE): test/mailard_test.c src/mj_mailard.o | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) $(MAILARD_INC) $^ \
	  $(MAILARD_DIR)/mailard.c $(LDFLAGS) $(LDLIBS) -o $@

bin/bench_1m$(EXE): test/bench_1m.c $(CORE_OBJ) | bin
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc $(MAILARD_INC) $^ $(MAILARD_LINK) $(LDFLAGS) $(LDLIBS) -o $@

clean:
	rm -f src/*.o bin/*.a bin/*$(EXE) bin/*.dll bin/*.so bin/*.dylib bin/*.mbcd mj-*.dll mj-*.so mj-*.dylib MochiJitty-*.mbcd
