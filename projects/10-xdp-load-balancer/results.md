# NGINX versus XDP load-balancer results

This project compares a containerized NGINX userspace UDP proxy with a custom
eBPF/XDP load balancer. Both expose the same virtual IP and distribute requests
across the same two UDP echo backend containers. NGINX receives and forwards
datagrams through userspace sockets; XDP rewrites and redirects packets in the
kernel.

The experiment runs on one eight-CPU Linux VM using Docker containers connected
by veth links, with 128 flows and 64-byte UDP payloads. `xdp-native` uses native
veth XDP, not a physical NIC's pre-SKB receive path. NGINX uses one worker.
Backends see the proxy address with NGINX and the original client address with
XDP.

## Matched-load comparison

Three repeats per mode, each with a three-second warmup and a 20-second measured
send phase. Values below are medians across repeats. The p99 reduction compares
each mode with NGINX at the same requested rate:
`100 * (NGINX p99 - mode p99) / NGINX p99`. Higher reductions are better.

| Requested requests/s | Mode | Delivered replies/s | Loss (%) | p99 RTT (us) | p99 reduction vs NGINX (%) |
| ---: | :--- | ---: | ---: | ---: | ---: |
| 50,000 | nginx | 49,984 | 0.000 | 5,739 | 0.00 |
| 50,000 | xdp-native | 49,984 | 0.000 | 1,895 | 66.98 |

At this load, both modes delivered the same throughput, while XDP's reported
p99 RTT was approximately 67% lower.

## Throughput sweep

One repeat per mode and rate, with a three-second warmup and a ten-second
measured send phase.

| Requested requests/s | Mode | Delivered replies/s | Loss (%) | p99 RTT (us) | p99 reduction vs NGINX (%) |
| ---: | :--- | ---: | ---: | ---: | ---: |
| 100,000 | nginx | 53,950 | 46.033 | 19,976 | 0.00 |
| 100,000 | xdp-native | 99,968 | 0.000 | 1,861 | 90.68 |
| 250,000 | nginx | 46,689 | 81.323 | 23,418 | 0.00 |
| 250,000 | xdp-native | 249,984 | 0.000 | 1,981 | 91.54 |
| 500,000 | nginx | 30,359 | 93.913 | 41,720 | 0.00 |
| 500,000 | xdp-native | 276,365 | 44.600 | 13,391 | 67.90 |
| 1,000,000 | nginx | 8,302 | 99.169 | 193,233 | 0.00 |
| 1,000,000 | xdp-native | 254,824 | 73.462 | 16,015 | 91.71 |

The NGINX path was already overloaded at 100,000 requested requests/s, and its
delivered throughput declined as offered load increased. XDP sustained 249,984
completed request/replies per second with no observed loss and approximately
2 ms p99 RTT. At that 250,000-request/s target, XDP delivered 5.35 times as many
replies as NGINX.

## Interpretation limits

Loss is the percentage of successfully submitted requests without a valid reply
by the receive cutoff, up to 200 ms after the send phase ends. It can reflect
request or reply drops anywhere along the path, or replies arriving too late;
it is not a direct count of packets dropped by the load balancer. Unsent pacing
slots are excluded. RTT is application-observed round-trip latency; the reported
percentiles are histogram exclusive upper bounds.

One 50,000-request/s XDP repeat recorded three generator UDP send-path errors.
Excluding it left two unflagged XDP repeats with a median p99 of 1,893.5 us,
consistent with the full-set result above. The 500,000- and
1,000,000-request/s XDP trials also triggered qualification warnings, so those
points do not establish an isolated load-balancer throughput ceiling.

These are single-VM, end-to-end software-networking results. The higher-rate
sweep has only one repeat per point and is exploratory, not a production or
physical-NIC capacity measurement.
