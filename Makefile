# Standalone build for scx_burst using the distro's clang, libbpf and bpftool.
#   make            build ./scx_burst, ./scx_simple and the test workloads
#   make clean
ARCH_RAW := $(shell uname -m)
ifeq ($(ARCH_RAW),x86_64)
  SRCARCH := x86
else ifeq ($(ARCH_RAW),aarch64)
  SRCARCH := arm64
else
  SRCARCH := $(ARCH_RAW)
endif

CLANG   ?= clang
CC      ?= cc
# Ubuntu ships bpftool inside linux-tools; fall back to any bpftool on PATH.
BPFTOOL ?= $(firstword $(wildcard /usr/lib/linux-tools/*/bpftool) $(shell command -v bpftool))
VMLINUX_BTF ?= /sys/kernel/btf/vmlinux

define get_sys_includes
$(shell $(1) -v -E - </dev/null 2>&1 \
	| sed -n '/<...> search starts here:/,/End of search list./{ s| \(/.*\)|-idirafter \1|p }')
endef

BPF_CFLAGS = -g -O2 -mcpu=v3 -target bpf -D__TARGET_ARCH_$(SRCARCH) \
	     -I. -Iinclude -Iinclude/bpf-compat \
	     $(call get_sys_includes,$(CLANG)) \
	     -Wall -Wno-compare-distinct-pointer-types
CFLAGS  = -g -O2 -Wall -I. -Iinclude
LDLIBS  = -lbpf -lelf -lz -lpthread

all: scx_burst scx_simple workloads

vmlinux.h:
	$(BPFTOOL) btf dump file $(VMLINUX_BTF) format c > $@

# scx_burst = this project; scx_simple = unmodified baseline from the kernel tree
%.bpf.o: %.bpf.c vmlinux.h
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@

%.bpf.skel.h: %.bpf.o
	$(BPFTOOL) gen object $*.linked.o $<
	$(BPFTOOL) gen skeleton $*.linked.o name $* > $@

scx_burst: scx_burst.c scx_burst.bpf.skel.h
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

scx_simple: scx_simple.c scx_simple.bpf.skel.h
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

workloads:
	$(MAKE) -C workloads

clean:
	rm -f scx_burst scx_simple *.o *.skel.h vmlinux.h
	$(MAKE) -C workloads clean

.PHONY: all clean workloads
