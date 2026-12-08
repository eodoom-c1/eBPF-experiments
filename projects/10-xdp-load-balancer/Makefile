CC ?= cc
CLANG ?= clang
BPFTOOL ?= bpftool
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g

OUTPUT := build
LIBBPF_CFLAGS = $(shell $(PKG_CONFIG) --cflags libbpf)
LIBBPF_LIBS = $(shell $(PKG_CONFIG) --libs libbpf)
MULTIARCH = $(shell $(CC) -dumpmachine)

.PHONY: all benchmark check clean
.DELETE_ON_ERROR:

all: $(OUTPUT)/xdp_lb

benchmark: all $(OUTPUT)/bench_io

$(OUTPUT):
	mkdir -p $@

$(OUTPUT)/xdp_lb.bpf.o: xdp_lb.bpf.c xdp_lb.h checksum_math.h | $(OUTPUT)
	$(PKG_CONFIG) --exists libbpf
	$(CLANG) -g -O2 -std=gnu11 -target bpf -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -idirafter /usr/include/$(MULTIARCH) -c $< -o $@

$(OUTPUT)/xdp_lb.skel.h: $(OUTPUT)/xdp_lb.bpf.o
	$(BPFTOOL) gen skeleton $< > $@

$(OUTPUT)/xdp_lb: xdp_lb.c xdp_lb.h $(OUTPUT)/xdp_lb.skel.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror \
		$(LIBBPF_CFLAGS) -I$(OUTPUT) xdp_lb.c -o $@ $(LDFLAGS) $(LIBBPF_LIBS)

$(OUTPUT)/checksum_test: checksum_test.c checksum_math.h xdp_lb.h | $(OUTPUT)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror $< -o $@ $(LDFLAGS)

$(OUTPUT)/bench_io: benchmark/bench_io.c xdp_lb.h | $(OUTPUT)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra -Werror $< -o $@ $(LDFLAGS)

check: $(OUTPUT)/checksum_test
	./$(OUTPUT)/checksum_test

clean:
	$(RM) $(OUTPUT)/xdp_lb $(OUTPUT)/xdp_lb.bpf.o $(OUTPUT)/xdp_lb.skel.h \
		$(OUTPUT)/checksum_test $(OUTPUT)/bench_io
