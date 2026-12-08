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

all: $(OUTPUT)/storage_latency $(OUTPUT)/io_workload

$(OUTPUT):
	mkdir -p $@

$(OUTPUT)/vmlinux.h: $(VMLINUX_BTF) | $(OUTPUT)
	$(BPFTOOL) btf dump file $< format c > $@

$(OUTPUT)/storage_latency.bpf.o: storage_latency.bpf.c storage_latency.h $(OUTPUT)/vmlinux.h | $(OUTPUT)
	$(PKG_CONFIG) --exists libbpf
	$(CLANG) -g -O2 -std=gnu11 -target bpf -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -isystem $(OUTPUT) -idirafter /usr/include/$(MULTIARCH) \
		-c $< -o $@

$(OUTPUT)/storage_latency.skel.h: $(OUTPUT)/storage_latency.bpf.o
	$(BPFTOOL) gen skeleton $< > $@

$(OUTPUT)/storage_latency: storage_latency.c storage_latency.h $(OUTPUT)/storage_latency.skel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -I$(OUTPUT) storage_latency.c \
		-o $@ $(LDFLAGS) $(LIBBPF_LIBS)

$(OUTPUT)/io_workload: io_workload.c | $(OUTPUT)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror $< -o $@ $(LDFLAGS)

clean:
	$(RM) $(OUTPUT)/storage_latency $(OUTPUT)/storage_latency.skel.h \
		$(OUTPUT)/storage_latency.bpf.o $(OUTPUT)/vmlinux.h $(OUTPUT)/io_workload
