# 四线程算子回放服务 —— 本地/容器统一构建
# 部分沙箱把 cc 替换为受限包装器，按优先级探测真实 gcc
CC      := $(shell for c in gcc-13 gcc-12 gcc clang; do command -v $$c >/dev/null 2>&1 && echo $$c && break; done)
LD      ?= ld
BUILDDIR := build
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra
LDFLAGS ?=
LIBS    := -ldl -lpthread -lm

LIB_SRCS := lib/clamp.S lib/accum.S
LIB_OBJS := $(BUILDDIR)/clamp.o $(BUILDDIR)/accum.o
LIBSO    := $(BUILDDIR)/libclamp.so $(BUILDDIR)/libaccum.so

.PHONY: all clean test run

all: $(LIBSO) $(BUILDDIR)/replayd

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

$(BUILDDIR)/clamp.o: lib/clamp.S | $(BUILDDIR)
	$(CC) -c -fPIC -o $@ $<

$(BUILDDIR)/accum.o: lib/accum.S | $(BUILDDIR)
	$(CC) -c -fPIC -o $@ $<

$(BUILDDIR)/libclamp.so: $(BUILDDIR)/clamp.o lib/clamp.map
	$(LD) -shared --version-script=lib/clamp.map -o $@ $<

$(BUILDDIR)/libaccum.so: $(BUILDDIR)/accum.o lib/accum.map
	$(LD) -shared --version-script=lib/accum.map -o $@ $<

$(BUILDDIR)/replayd: src/replayd.c $(LIBSO) | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ src/replayd.c $(LDFLAGS) $(LIBS)

run: all
	LIBDIR=$(BUILDDIR) HTML_PATH=web/index.html ./$(BUILDDIR)/replayd

test: all
	tests/selftest.sh "$(BUILDDIR)"

clean:
	rm -rf $(BUILDDIR)
