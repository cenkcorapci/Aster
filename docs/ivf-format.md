# IVF index file

Normative layout of `aster/index/ivf.*` (since 1.7.0). What the index does and when to
use it: [indexing reference](indexing.md#12-index-kinds). The file is derived data: a
missing or damaged one is built again from the vectors in the
[segment file](sstable-format.md).

| Item | Value |
| --- | --- |
| Path | `index/seg_<id:06llu>.ivf`, or `index/seg_<id>.<field>.ivf` for a named vector |
| Size | 68 + 4 × (lists × dimension + lists + 1 + rows) bytes |
| Integers and floats | 32 bits, little-endian |
| CRC | CRC-32 (IEEE) of all bytes before it |

| Offset | Content |
| --- | --- |
| 0 | Magic `0x41495646` (`AIVF`) |
| 4 | Format version, `1` |
| 8 | Metric: 0 L2, 1 dot, 2 cosine, 3 L1, 4 Hamming, 5 Jaccard |
| 12 | Dimension |
| 16 | Number of lists, 1 to 65,536 |
| 20 | Number of rows that have the vector |
| 24 | Lists to read per search as configured, 0 for the default |
| 28 | Reserved, 0 |
| 32 | Segment id, 64 bits |
| 40 | Reserved, 24 zero bytes |
| 64 | Centroids: lists × dimension floats |
| … | Starts: lists + 1 ascending positions in the rows below; the first is 0, the last the number of rows |
| … | Rows: the row numbers of list 0, then of list 1 and so on, ascending in each list |
| end − 4 | CRC |

Readers map the file and use it in place. They check the CRC, that the sizes add up, and
that every position and list is in range.
