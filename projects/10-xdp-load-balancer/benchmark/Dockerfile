FROM debian:trixie-slim AS builder
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    build-essential clang bpftool libbpf-dev libelf-dev zlib1g-dev pkg-config \
    && rm -rf /var/lib/apt/lists
WORKDIR /source
COPY Makefile xdp_lb.c xdp_lb.bpf.c xdp_lb.h checksum_math.h ./
COPY benchmark/bench_io.c ./benchmark/bench_io.c
RUN make benchmark

FROM debian:trixie-slim
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    libbpf1 iproute2 ethtool nginx libnginx-mod-stream util-linux \
    && rm -rf /var/lib/apt/lists
COPY --from=builder /source/build/xdp_lb /source/build/bench_io /usr/local/bin/
COPY benchmark/nginx.conf /etc/nginx/p10-benchmark.conf
USER 65534:65534
RUN nginx -t -c /etc/nginx/p10-benchmark.conf -e stderr
USER root
CMD ["sleep", "infinity"]
