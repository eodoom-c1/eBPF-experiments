CC ?= cc
CLANG ?= clang
BPFTOOL ?= bpftool
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g

OUTPUT := build
LIBBPF_CFLAGS = $(shell $(PKG_CONFIG) --cflags libbpf)
LIBBPF_LIBS = $(shell $(PKG_CONFIG) --libs libbpf)
MULTIARCH = $(shell $(CC) -dumpmachine)

.PHONY: all clean
.DELETE_ON_ERROR:

all: $(OUTPUT)/xdp_guard

$(OUTPUT):
	mkdir -p $@

$(OUTPUT)/xdp_guard.bpf.o: xdp_guard.bpf.c xdp_guard.h | $(OUTPUT)
	$(PKG_CONFIG) --exists libbpf
	$(CLANG) -g -O2 -std=gnu11 -target bpf -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -idirafter /usr/include/$(MULTIARCH) \
		-c $< -o $@

$(OUTPUT)/xdp_guard.skel.h: $(OUTPUT)/xdp_guard.bpf.o
	$(BPFTOOL) gen skeleton $< > $@

$(OUTPUT)/xdp_guard: xdp_guard.c xdp_guard.h $(OUTPUT)/xdp_guard.skel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -I$(OUTPUT) xdp_guard.c \
		-o $@ $(LDFLAGS) $(LIBBPF_LIBS)

clean:
	$(RM) $(OUTPUT)/xdp_guard $(OUTPUT)/xdp_guard.skel.h $(OUTPUT)/xdp_guard.bpf.o
