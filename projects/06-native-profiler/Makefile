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

all: $(OUTPUT)/native_profile $(OUTPUT)/workload

$(OUTPUT):
	mkdir -p $@

$(OUTPUT)/vmlinux.h: $(VMLINUX_BTF) | $(OUTPUT)
	$(BPFTOOL) btf dump file $< format c > $@

$(OUTPUT)/native_profile.bpf.o: native_profile.bpf.c native_profile.h $(OUTPUT)/vmlinux.h | $(OUTPUT)
	$(PKG_CONFIG) --exists libbpf
	$(CLANG) -g -O2 -std=gnu11 -target bpf -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -isystem $(OUTPUT) -idirafter /usr/include/$(MULTIARCH) \
		-c $< -o $@

$(OUTPUT)/native_profile.skel.h: $(OUTPUT)/native_profile.bpf.o
	$(BPFTOOL) gen skeleton $< > $@

$(OUTPUT)/native_profile: native_profile.c native_profile.h $(OUTPUT)/native_profile.skel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -I$(OUTPUT) native_profile.c \
		-o $@ $(LDFLAGS) $(LIBBPF_LIBS)

$(OUTPUT)/workload: workload.c | $(OUTPUT)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror \
		-fno-omit-frame-pointer -fno-optimize-sibling-calls $< -o $@ $(LDFLAGS)

clean:
	$(RM) $(OUTPUT)/native_profile $(OUTPUT)/native_profile.skel.h \
		$(OUTPUT)/native_profile.bpf.o $(OUTPUT)/vmlinux.h $(OUTPUT)/workload
