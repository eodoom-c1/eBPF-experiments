CC ?= cc
CLANG ?= clang
BPFTOOL ?= bpftool
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
VMLINUX_BTF ?= /sys/kernel/btf/vmlinux

OUTPUT := build
LIBBPF_CFLAGS = $(shell $(PKG_CONFIG) --cflags libbpf)
LIBBPF_LIBS = $(shell $(PKG_CONFIG) --libs libbpf)
MULTIARCH = $(shell $(CC) -dumpmachine)

.PHONY: all clean
.DELETE_ON_ERROR:

all: $(OUTPUT)/syscall_latency

$(OUTPUT):
	mkdir -p $@

$(OUTPUT)/vmlinux.h: $(VMLINUX_BTF) | $(OUTPUT)
	$(BPFTOOL) btf dump file $< format c > $@

$(OUTPUT)/syscall_latency.bpf.o: syscall_latency.bpf.c syscall_latency.h $(OUTPUT)/vmlinux.h | $(OUTPUT)
	$(PKG_CONFIG) --exists libbpf
	$(CLANG) -g -O2 -std=gnu11 -target bpf -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -isystem $(OUTPUT) -idirafter /usr/include/$(MULTIARCH) \
		-c $< -o $@

$(OUTPUT)/syscall_latency.skel.h: $(OUTPUT)/syscall_latency.bpf.o
	$(BPFTOOL) gen skeleton $< > $@

$(OUTPUT)/syscall_latency: syscall_latency.c syscall_latency.h $(OUTPUT)/syscall_latency.skel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -I$(OUTPUT) syscall_latency.c \
		-o $@ $(LDFLAGS) $(LIBBPF_LIBS)

clean:
	$(RM) $(OUTPUT)/syscall_latency $(OUTPUT)/syscall_latency.skel.h \
		$(OUTPUT)/syscall_latency.bpf.o $(OUTPUT)/vmlinux.h
