# RFC-005 D2: how level-0 links are stored, measured

Companion to [RFC-005](RFC-005-INNODB-INDEX-STORAGE.md) and its
[Phase 3 measurements](RFC-005-PHASE3-MEASUREMENTS.md). Phase 3 found that a
checkpoint rewrites all or nearly all link chunks and recommended reopening D2
(the links layout) after measuring inserts drawn from real data and layouts with
small groups. This is that measurement. It also revisits D5 (vector chunk size),
which the same runs cover.

## Summary

1. **Real data behaves like uniform random data.** A new row changes the links of
   nodes spread over the whole id range. On sift (900,000 × 128), 1,000 inserts
   taken from the dataset's own held-out rows changed 1.9% of the link nodes and
   all 454 link chunks.
2. **No group size helps except one node per row.** Groups of 16 nodes cut the
   link bytes of a 1,000-row change by 1.1 to 4 times, depending on the dataset
   and the change, and of a 10,000-row change by almost nothing. Groups of 64
   save a third at best (1,000 inserts on sift) and nothing otherwise.
3. **One node per link row writes few bytes for small changes and costs
   everywhere else.** After 1,000 inserts on sift the checkpoint wrote 5 MB
   instead of 122 MB (redo 12.5 MB instead of 140 MB). After 10,000 inserts it
   wrote 29 MB instead of 129 MB but generated more redo (260 MB against 163 MB)
   and took 6.5 s instead of 2.0 s. The save is 53% slower, the reload 71%
   slower, and the index is 957,000 rows instead of 57,000.
4. **Fewer bytes did not mean a shorter checkpoint.** Checkpoint time follows the
   number of rows written and deleted more than their size, and the checkpoint's
   duration is what holds back online updates.
5. **Scattered updates are a vector-chunk problem, not a link problem.** On sift,
   1,000 updates rewrote every vector chunk (475 of the 594 MB written) with 4 MB
   chunks and 402 of 447 with 1 MB chunks. With one node per vector row the same
   checkpoint wrote 6 MB in 2.6 s instead of 594 MB in 9.8 s, at the price of a
   reload 2.5 times slower and an index 25% larger.

## Recommendations

| Decision | Recommendation |
|---|---|
| **D2** links layout | Keep chunks and the 256 KB default. No layout between 16 and 2,048 nodes per row is selective, and one node per row trades a smaller write for a slower save, a slower load and, for larger changes, a slower checkpoint with more redo. `myvector_index_lnk_chunk_bytes=64` remains available where the bytes written by small, frequent checkpoints matter more than their duration. |
| **D5** vector chunk size | Keep 4 MB for now. A smaller chunk only helps when a checkpoint's updates are fewer than the index's chunks: 1 MB halved the write at 1M × 768 in Phase 3 and changed nothing at 900,000 × 128 here. What decides it is nodes per chunk, not bytes. If the default is changed, a target in nodes (a few hundred) would fit both cases better than a byte size; that is a separate change and is not measured here. |
| **D12** asynchronous checkpoints | Do this next. The layout cannot make checkpoints short, so the remaining way to stop them from holding back online updates is not to pause the listener while they are written. |
| Per-row write path | Worth profiling before D2 is reopened again. With one node per row the checkpoint's time went with the number of rows; each row is a hex literal in a multi-row `INSERT` and then a `DELETE` of its previous version. Where that time goes was not measured. If the cost per row fell several times, finding 3 would change. |

Nothing is changed by this report.

## Method

- MySQL 8.4.13, component built from `main` with [#332](https://github.com/askdba/myvector/pull/332),
  `storage=innodb`, `online=Y`, M=16, 16 build threads, 16 GB buffer pool, 8 GB
  redo log. Host: OCI Ampere A1, 16 cores, 94 GB. One run per configuration, one
  fresh server each.
- **Held-out changes.** The index is built on a random part of the dataset's
  `train` vectors. Inserts are held-out vectors; an update gives a randomly
  chosen existing row a held-out vector. Every held-out vector is used once. The
  split and the changes are the same in every run of a dataset.
- Each change (1,000 inserts, 10,000 inserts, 1,000 updates, 10,000 updates, in
  that order) is followed by exactly one checkpoint (`myvector_checkpoint_interval=300`).
- The checkpoint log line says how many link nodes changed and how many groups of
  1, 16, 64, 256 and 2,048 consecutive node ids they fall in, so one run at the
  default layout tells what every layout would have written. Layouts of 1, 16
  and 64 nodes per row were also built, to measure save, load and checkpoint
  time, which the counts cannot give.

| Dataset | Built on | Held out | Metric |
|---|---|---|---|
| fashion-mnist-784-euclidean | 36,000 | 24,000 (40%) | L2 |
| nytimes-256-angular | 260,785 | 28,976 (10%) | Cosine |
| sift-128-euclidean | 900,000 | 100,000 (10%) | L2 |
| uniform random, 768 dimensions | 1,000,000 | changes are uniform random too | L2 |

## What a change touches

| Dataset | Nodes | Change | Link nodes changed | Share of nodes | Groups of 16 | of 64 | of 256 | of 2,048 |
|---|---|---|---|---|---|---|---|---|
| fashion-mnist 784 | 37,000 | 1,000 inserts | 12,634 | 34.1% | 2,307 | 579 | 145 | 19 |
| fashion-mnist 784 | 47,000 | 10,000 inserts | 41,312 | 87.9% | 2,938 | 735 | 184 | 23 |
| fashion-mnist 784 | 47,000 | 1,000 updates | 24,766 | 52.7% | 2,938 | 735 | 184 | 23 |
| fashion-mnist 784 | 47,000 | 10,000 updates | 44,344 | 94.3% | 2,938 | 735 | 184 | 23 |
| nytimes 256 | 261,785 | 1,000 inserts | 16,206 | 6.2% | 10,146 | 3,998 | 1,023 | 128 |
| nytimes 256 | 271,785 | 10,000 inserts | 115,569 | 42.5% | 16,985 | 4,247 | 1,062 | 133 |
| nytimes 256 | 271,785 | 1,000 updates | 37,783 | 13.9% | 15,233 | 4,244 | 1,062 | 133 |
| nytimes 256 | 271,785 | 10,000 updates | 197,855 | 72.8% | 16,987 | 4,247 | 1,062 | 133 |
| sift 128 | 901,000 | 1,000 inserts | 16,826 | 1.9% | 13,914 | 9,551 | 3,484 | 440 |
| sift 128 | 911,000 | 10,000 inserts | 152,801 | 16.8% | 53,402 | 14,234 | 3,559 | 445 |
| sift 128 | 911,000 | 1,000 updates | 41,062 | 4.5% | 29,422 | 13,361 | 3,559 | 445 |
| sift 128 | 911,000 | 10,000 updates | 330,744 | 36.3% | 56,876 | 14,235 | 3,559 | 445 |
| uniform 768 | 1,001,000 | 1,000 inserts | 13,098 | 1.3% | 11,177 | 8,539 | 3,713 | 489 |
| uniform 768 | 1,011,000 | 10,000 inserts | 76,338 | 7.6% | 41,818 | 15,542 | 3,950 | 494 |
| uniform 768 | 1,011,000 | 1,000 updates | 26,568 | 2.6% | 21,671 | 12,659 | 3,944 | 494 |
| uniform 768 | 1,011,000 | 10,000 updates | 150,283 | 14.9% | 58,082 | 15,797 | 3,950 | 494 |

"Share of nodes" is of the index's nodes when the checkpoint ran. The index has
about 1,985 nodes per link chunk at the default, so the last column is close to
the number of link chunks rewritten.

On sift, one inserted row changed the links of about 17 nodes at 1,000 inserts
and 15 at 10,000; one updated vector about 41 and 33. Those nodes are spread
evenly enough over the id range that 1,000 inserts already reach 13,914 of the
56,300 groups of 16.

## Layouts built

Link rows written, megabytes written by the whole checkpoint (vectors, links and
upper-level rows) and its duration.

**sift 128**

| Nodes per link row | Link rows | Save (s) | Stored (MB) | Reload (s) | 1,000 inserts: link rows, MB, s | 10,000 inserts: link rows, MB, s | 1,000 updates: link rows, MB, s | 10,000 updates: link rows, MB, s |
|---|---|---|---|---|---|---|---|---|
| 1 | 900,000 | 17.3 | 678.6 | 7.2 | 16,823, 5.3, 4.1 | 152,797, 29.1, 6.5 | 41,036, 479.3, 10.1 | 330,700, 518.8, 14.6 |
| 16 | 56,250 | 11.8 | 632.4 | 4.4 | 13,916, 32.5, 2.5 | 53,420, 121.8, 4.4 | 29,398, 536.0, 9.3 | 56,878, 595.2, 9.0 |
| 64 | 14,063 | 12.1 | 733.1 | 4.3 | 9,558, 83.8, 2.6 | 14,234, 129.2, 2.8 | 13,358, 586.7, 10.0 | 14,235, 595.3, 8.5 |
| 1,985 | 454 | 11.3 | 628.2 | 4.2 | 454, 122.0, 2.5 | 459, 129.2, 2.0 | 459, 594.1, 9.8 | 459, 595.2, 8.0 |

**nytimes 256**

| Nodes per link row | Link rows | Save (s) | Stored (MB) | Reload (s) | 1,000 inserts: link rows, MB, s | 10,000 inserts: link rows, MB, s | 1,000 updates: link rows, MB, s | 10,000 updates: link rows, MB, s |
|---|---|---|---|---|---|---|---|---|
| 1 | 260,785 | 9.2 | 350.4 | 4.5 | 16,196, 4.0, 1.6 | 115,693, 27.9, 3.7 | 37,748, 285.6, 8.0 | 198,376, 307.5, 9.6 |
| 16 | 16,300 | 7.5 | 333.6 | 3.8 | 10,153, 23.3, 1.5 | 16,981, 48.5, 2.2 | 15,265, 312.9, 7.3 | 16,987, 317.2, 5.6 |
| 64 | 4,075 | 7.4 | 362.9 | 3.7 | 3,993, 35.6, 1.1 | 4,247, 48.5, 1.1 | 4,245, 316.5, 6.4 | 4,247, 317.2, 5.1 |
| 1,985 | 132 | 7.8 | 329.4 | 3.7 | 132, 36.4, 0.8 | 137, 48.5, 0.9 | 137, 316.5, 6.1 | 137, 317.2, 4.9 |

**uniform 768**

| Nodes per link row | Link rows | Save (s) | Stored (MB) | Reload (s) | 1,000 inserts: link rows, MB, s | 10,000 inserts: link rows, MB, s | 1,000 updates: link rows, MB, s | 10,000 updates: link rows, MB, s |
|---|---|---|---|---|---|---|---|---|
| 1 | 1,000,000 | 80.3 | 3,338.8 | 39.6 | 13,161, 8.1, 5.1 | 76,687, 43.5, 4.5 | 26,527, 2,316.9, 50.4 | 150,940, 3,134.6, 60.4 |
| 1,985 | 504 | 78.1 | 3,275.9 | 36.7 | 505, 138.4, 3.8 | 510, 166.8, 2.3 | 510, 2,446.8, 52.0 | 510, 3,248.1, 53.4 |

The counts from the log agree with what the built layouts wrote: on sift after
1,000 inserts the default run predicted 16,826 rows at one node per row, 13,914
at 16 and 9,551 at 64, and the runs built that way wrote 16,823, 13,916 and
9,558 (each run builds its own graph, so they are not identical).

Link bytes alone (rows written times the row's size):

**sift 128**

| Nodes per link row | 1,000 inserts (MB) | 10,000 inserts (MB) | 1,000 updates (MB) | 10,000 updates (MB) |
|---|---|---|---|---|
| 1 | 2.2 | 20.2 | 5.4 | 43.7 |
| 16 | 29.4 | 112.8 | 62.1 | 120.1 |
| 64 | 80.7 | 120.2 | 112.8 | 120.3 |
| 1,985 | 119.0 | 120.3 | 120.3 | 120.3 |

**nytimes 256**

| Nodes per link row | 1,000 inserts (MB) | 10,000 inserts (MB) | 1,000 updates (MB) | 10,000 updates (MB) |
|---|---|---|---|---|
| 1 | 2.1 | 15.3 | 5.0 | 26.2 |
| 16 | 21.4 | 35.9 | 32.2 | 35.9 |
| 64 | 33.7 | 35.9 | 35.9 | 35.9 |
| 1,985 | 34.6 | 35.9 | 35.9 | 35.9 |

**uniform 768**

| Nodes per link row | 1,000 inserts (MB) | 10,000 inserts (MB) | 1,000 updates (MB) | 10,000 updates (MB) |
|---|---|---|---|---|
| 1 | 1.7 | 10.1 | 3.5 | 19.9 |
| 1,985 | 132.3 | 133.6 | 133.6 | 133.6 |

## Whole layouts on sift

Megabytes the checkpoint wrote, InnoDB redo generated between the change and the
end of its checkpoint (the table's own rows included, the same in every row),
and the checkpoint's duration.

| Layout | Rows stored | Save (s) | Stored (MB) | Reload (s) | 1,000 inserts: MB, redo MB, s | 10,000 inserts: MB, redo MB, s | 1,000 updates: MB, redo MB, s | 10,000 updates: MB, redo MB, s |
|---|---|---|---|---|---|---|---|---|
| 4 MB vector chunks, 256 KB link chunks (default) | 57,262 | 11.3 | 628.2 | 4.2 | 122.0, 140.2, 2.5 | 129.2, 163.1, 2.0 | 594.1, 645.7, 9.8 | 595.2, 677.6, 8.0 |
| 1 MB vector chunks, 256 KB link chunks | 57,598 | 9.9 | 640.8 | 4.2 | 120.0, 138.0, 2.4 | 127.2, 161.1, 1.9 | 541.8, 599.6, 8.0 | 595.3, 686.6, 7.4 |
| 4 MB vector chunks, one node per link row | 956,817 | 17.3 | 678.6 | 7.2 | 5.3, 12.5, 4.1 | 29.1, 259.5, 6.5 | 479.3, 559.6, 10.1 | 518.8, 859.9, 14.6 |
| one node per row, vectors and links | 1,856,699 | 22.4 | 787.6 | 10.3 | 2.8, 10.0, 7.4 | 26.1, 257.4, 6.2 | 6.1, 56.6, 2.6 | 50.2, 371.7, 11.0 |

## Vector chunks

| Dataset | Vector chunk | Vector chunks at build | Change | Vector nodes changed | Vector chunks written | Checkpoint (MB) | Checkpoint (s) |
|---|---|---|---|---|---|---|---|
| sift 128 | 4 MB | 112 | 1,000 inserts | 1,000 | 1 | 122.0 | 2.5 |
| sift 128 | 4 MB | 112 | 10,000 inserts | 10,000 | 2 | 129.2 | 2.0 |
| sift 128 | 4 MB | 112 | 1,000 updates | 1,000 | 113 | 594.1 | 9.8 |
| sift 128 | 4 MB | 112 | 10,000 updates | 10,000 | 113 | 595.2 | 8.0 |
| sift 128 | 1 MB | 447 | 1,000 inserts | 1,000 | 1 | 120.0 | 2.4 |
| sift 128 | 1 MB | 447 | 10,000 inserts | 10,000 | 6 | 127.2 | 1.9 |
| sift 128 | 1 MB | 447 | 1,000 updates | 1,000 | 402 | 541.8 | 8.0 |
| sift 128 | 1 MB | 447 | 10,000 updates | 10,000 | 452 | 595.3 | 7.4 |
| nytimes 256 | 4 MB | 65 | 1,000 inserts | 1,000 | 1 | 36.4 | 0.8 |
| nytimes 256 | 4 MB | 65 | 10,000 inserts | 10,000 | 3 | 48.5 | 0.9 |
| nytimes 256 | 4 MB | 65 | 1,000 updates | 1,000 | 67 | 316.5 | 6.1 |
| nytimes 256 | 4 MB | 65 | 10,000 updates | 10,000 | 67 | 317.2 | 4.9 |
| nytimes 256 | 1 MB | 257 | 1,000 inserts | 1,000 | 2 | 36.4 | 0.8 |
| nytimes 256 | 1 MB | 257 | 10,000 inserts | 10,000 | 11 | 47.5 | 1.0 |
| nytimes 256 | 1 MB | 257 | 1,000 updates | 1,000 | 261 | 309.6 | 5.9 |
| nytimes 256 | 1 MB | 257 | 10,000 updates | 10,000 | 268 | 317.2 | 5.0 |

Inserts go to the last vector chunks whatever their size. Updates are spread:
with 2,016 nodes per 1 MB chunk at 128 dimensions, 1,000 updates over 900,000
rows still reach nine chunks in ten.

## Limits of this measurement

- One run per configuration, on one host and one MySQL version. Durations of a
  few seconds vary by tenths of a second between runs.
- The first change of every run (1,000 inserts) follows three index loads, and
  the first checkpoint after a load also looks for rows an interrupted
  checkpoint may have left. That search grows with the number of rows, so it is
  probably part of why the 1,000-insert checkpoints of the small-row layouts
  took longer (4.1 s and 7.4 s on sift, against 2.5 s at the default); its share
  was not measured. The later changes do not include it.
- Deletes were not measured.
- fashion-mnist is small enough that 1,000 inserts change a third of its nodes;
  it is listed for completeness and decides nothing.
- nytimes has 239 zero vectors, which a cosine index does not accept from online
  inserts ([#334](https://github.com/askdba/myvector/issues/334)); the benchmark
  drops them.
- Only M=16 was measured. A larger M makes each link record larger and each
  insert change more nodes.

## Reproducing

```bash
python3 scripts/bench-innodb-storage.py --component-dir dist/component-8.4 \
    --tier t2 --hdf5 sift-128-euclidean.hdf5 --changes heldout \
    --storage innodb --profile sized --interval 300 \
    --inserts 1000,10000 --updates 1000,10000 \
    --measure build,load,search,ckpt --lnk-chunk 64 \
    --output results/rfc005-d2/sift-lnk64.json
python3 scripts/bench-innodb-storage-d2-report.py results/rfc005-d2
```

Result files: `results/rfc005-d2/`.
