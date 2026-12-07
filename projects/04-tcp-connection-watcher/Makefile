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

all: $(OUTPUT)/tcp_watch

$(OUTPUT):
	mkdir -p $@

$(OUTPUT)/vmlinux.h: $(VMLINUX_BTF) | $(OUTPUT)
	$(BPFTOOL) btf dump file $< format c > $@

$(OUTPUT)/tcp_watch.bpf.o: tcp_watch.bpf.c tcp_watch.h $(OUTPUT)/vmlinux.h | $(OUTPUT)
	$(PKG_CONFIG) --exists libbpf
	$(CLANG) -g -O2 -std=gnu11 -target bpf -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -isystem $(OUTPUT) -idirafter /usr/include/$(MULTIARCH) \
		-c $< -o $@

$(OUTPUT)/tcp_watch.skel.h: $(OUTPUT)/tcp_watch.bpf.o
	$(BPFTOOL) gen skeleton $< > $@

$(OUTPUT)/tcp_watch: tcp_watch.c tcp_watch.h $(OUTPUT)/tcp_watch.skel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -I$(OUTPUT) tcp_watch.c \
		-o $@ $(LDFLAGS) $(LIBBPF_LIBS)

clean:
	$(RM) $(OUTPUT)/tcp_watch $(OUTPUT)/tcp_watch.skel.h \
		$(OUTPUT)/tcp_watch.bpf.o $(OUTPUT)/vmlinux.h
