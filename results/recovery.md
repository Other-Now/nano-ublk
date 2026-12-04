| variant | trials | recovered | kill→ready ms (median, max) | EBUSY wait ms (median) | app write errors | acked blocks lost or zeroed |
|---|---:|---:|---:|---:|---:|---:|
| file-reissue | 5 | 5 | 56, 87 | 6.9 | 0–0 | 0 |
| file-fail | 5 | 5 | 691, 946 | 667.4 | 10–13 | 0 |
| ram-reissue | 5 | 5 | 62, 899 | 6.8 | 0–0 | 3945–29669 |
| file-none | 1 | 0 | nan, nan | nan | 22628–22628 | device gone |
