| fault | fencing | timeout | trials | failover stall ms (median, max) | writer max latency ms (median) | lost acked blocks (total) | trials with loss | stale writes rejected / applied |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| kill -9 primary | fence | 200 | 10 | 0.6, 203.3 | 12.5 | 0 | 0 | 1 / 0 |
| SIGSTOP primary | fence | 200 | 10 | 206.3, 212.6 | 214.8 | 0 | 0 | 12 / 0 |
| SIGSTOP primary | nofence | 200 | 10 | 208.5, 213.1 | 212.1 | 11 | 7 | 0 / 11 |
| SIGSTOP primary | fence | 50 | 10 | 53.1, 56.0 | 58.0 | 0 | 0 | 13 / 0 |
