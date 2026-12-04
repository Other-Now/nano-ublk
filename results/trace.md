| run | requests | issue → server sees it | server work | commit → complete | total |
|---|---:|---:|---:|---:|---:|
| ram-qd1 | 20000 | 13.8 / 142.4 | 2.7 / 50.3 | 1.9 / 16.2 | 19.7 / 176.4 |
| file-qd1 | 20000 | 11.7 / 59.8 | 23.6 / 114.5 | 1.8 / 4.6 | 37.7 / 151.2 |
| ram-qd32 | 20000 | 57.3 / 367.5 | 1.4 / 15.9 | 29.6 / 179.5 | 91.4 / 510.1 |

µs, p50 / p99. ftrace: block_rq_issue/complete + the server's trace_marker lines, TSC clock, joined by sector.

| tracing | QD1 IOPS | p50 µs | p99 µs |
|---|---:|---:|---:|
| none | 31.2k | 24.4 | 101.9 |
| ftrace | 26.9k | 28.5 | 111.1 |
| bpftrace | 10.0k | 67.1 | 544.8 |
