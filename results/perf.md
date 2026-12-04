| device | QD1 IOPS | QD1 p50 / p99 µs | QD32 IOPS | QD32 p99 µs | QD128 IOPS | QD128 p99 µs |
|---|---:|---:|---:|---:|---:|---:|
| null_blk | 374.5k | 1.9 / 4.8 | 335.1k | 395.3 | 335.1k | 1335.3 |
| ublk-null | 27.2k | 26.0 / 142.3 | 162.3k | 684.0 | 142.7k | 3326.0 |
| brd | 259.8k | 2.3 / 26.5 | 187.3k | 921.6 | 235.4k | 1974.3 |
| nano_blk | 208.5k | 3.1 / 30.1 | 168.7k | 831.5 | 132.8k | 4489.2 |
| ublk-ram | 25.9k | 27.8 / 166.9 | 193.2k | 585.7 | 190.4k | 2072.6 |
| loop | 23.1k | 28.8 / 203.8 | 155.0k | 1466.4 | 208.1k | 2441.2 |
| ublk-file | 8.9k | 67.1 / 741.4 | 114.9k | 1171.5 | 134.7k | 4145.2 |

fio randread 4 KiB, O_DIRECT, io_uring engine, 1 job; median of 3 runs; latency = total (submit to completion), --lat_percentiles=1.
