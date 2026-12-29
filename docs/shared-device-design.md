# One file for many stores, and one flush

**Status:** 2026-12-27, approved by the user ("a common flush for the shards of one disk"). What is built, and what it costs, is in section 6.

## 1. Why

A shard of actors is a store of its own, with its own writer ([actors-shard-design.md](actors-shard-design.md)). A commit flushes the disk twice (once since [oltp-single-flush-design.md](oltp-single-flush-design.md), F3): after the data, and after the header. With a file for each shard every flush is asked for apart, and a disk does not do them side by side. The NVMe disk of the measurements makes about 1,100 flushes a second in all, from 4 files or from 24. So 24 shards with 64 waiting clients gave 1,130 answers a second, and one shard gave 7,800.

The probe before this design, commits of 64 KB with two flushes, a thread for each writer:

| Writers | A file for each | One file, each its flush | One file, one flush for all that wait |
|---|---|---|---|
| 1 | 398 commits a second | 403 | 401 |
| 4 | 584 | 539 | 659 |
| 12 | 570 | 562 | 1,941 |
| 24 | 556 | 547 | 3,632 |

Both parts are needed: one file, and somebody who flushes for all.

**Why one file.** `fdatasync` of a file makes that file's finished writes durable, and promises nothing of another's. On ext4 it often helps the other file too, since the disk's own cache is flushed whole, but newly allocated blocks need the file system's journal, and nobody guarantees it. `syncfs` does promise it, and writes out everything else on the file system with it.

## 2. The device

`store::SharedDevice` is over one `BlockDevice` and has N **parts**, each a `BlockDevice` with laws L1 to L5 of its own. A store takes a part as it takes any device, so its format, its commits and its recovery are what they were.

- **Parts lie in turns.** The first megabyte is the header's. After it come rows of N chunks of 16 MB, and chunk `k` of part `i` is the `i`-th of row `k`. No map is needed, N and the chunk's size are in the header and never change.
- **Space is taken where a part grows** (`BlockDevice::allocate(pos, length)`, `fallocate` in a file). The chunks of parts that are smaller are holes: the file's size shows more than it takes on the disk. A partition has no holes, there the largest part decides.
- **The header is written last**, by `seal()`, when all parts have what they begin with. A device without it was never finished and is made again; one with a damaged header is an error.

## 3. The flush

A part's `barrier()` returns when a flush has ended that began after the call. If none is under way the caller makes it, for all who have come by then. If one is under way it may have begun too early, so the caller waits for its end, and then one of those who wait makes the next, for all of them.

**A flush waits for those who are writing.** This disk holds up the writes that come during a flush: a block of 4 KB takes 0.03 ms by itself and 0.93 ms beside flushes, in one file or in many. A store writes a commit's blocks one after another, about 15 of them, and with other shards' flushes going on all the time each block met one. So before a flush begins it waits for the
parts that wrote since their last barrier. Their writes meet no flush then, and they share this one. The probe, 24 shards, 15 blocks a commit:

| | A commit |
|---|---|
| blocks one by one, flushes at once | 10.8 ms |
| all blocks of a commit together (io_uring) | 6.0 ms |
| blocks one by one, a flush waits for the writers | 3.3 ms |
| both | 3.2 ms |
| one shard alone | 3.0 ms |

The wait has bounds. It is no longer than a flush takes on average, so where flushes cost nothing nobody waits. A part whose last write was more than 0.15 ms ago does not count: its cache wrote something back, and it does other work. And a lone writer finds nobody to wait for, and pays what it paid before.

A FUA write is a write and a barrier here, whatever the device can do, so that headers share their flush as well.

**A flush that fails is the end** for all parts, until the device is opened again. The kernel reports lost writes once. A part that did not wait at that moment would get a success from the next flush, over writes of its own that are gone. So every later barrier of any part returns the first error, and each store refuses writers from then on, as after a failed barrier of its own (E59 in [store-spec.md](store-spec.md)).

A thread that waits sleeps. That fits the shards' threads, which have nothing else to do; a fiber of a reactor would hold up its whole thread. Shards inside of msqld's reactors need a barrier that a fiber waits for.

## 4. The shards

A directory has one file, `shards.data`, for all its shards. It is locked while they are open. A directory is one disk; several disks are several directories for now.

One shard by itself (`Shard::open(path)`) stays a file.

## 5. Laws

- **SD1. A part is a device**: L1 to L5 hold for each, whatever the others do.
- **SD2. Apart.** No write, growth or discard of a part shows in another.
- **SD3. A barrier covers its caller.** When `barrier()` has returned, a flush has ended that began after the call.
- **SD4. Shared.** While a flush is under way at most one more is needed for all who ask meanwhile.
- **SD5. A failed flush is told to all**, and no barrier succeeds after it.
- **SD6. Made or not.** A device whose making was cut is NOT_FOUND, never a device with parts missing.
- **SD7. No long wait.** A flush waits for the writes of other parts no longer than a flush takes, and not at all for a part that wrote and then fell silent.

`tests/unit/shared_device_test.cpp`: SD1 and SD2 against a model, in memory and in a file, with an open in between; SD3 to SD5 and SD7 with threads over a device that counts its flushes; SD6 with each field of the header damaged; and two OLTP stores on one device that stops at each of its operations, with what had not been flushed kept or lost.

## 6. What is built, and what it costs

Built 2026-12-27: `store::SharedDevice`, `BlockDevice::allocate`, `create_oltp_store` and `open_oltp_store` over a device, `Shards` in one file. An OLTP store over a device has no read contexts, since they open the store by its path.

`benchmarks/actors_bench many 5000 3 SHARDS CLIENTS DIR 4`, ext4 on the NVMe disk, every message durable, answers a second when each client waits for each of its messages:

| Shards | 64 clients, a file for each shard | 64 clients, one file | 512 clients, one file |
|---|---|---|---|
| 1 | 7,800 | 8,100 | 18,600 |
| 2 | 7,300 | 9,800 | |
| 4 | 4,300 | 8,100 | 38,700 |
| 8 | 2,900 | 8,800 | |
| 24 | 1,130 | 8,300 | 46,300 |

One client gets 280 to 340 answers a second from any number of shards, as before. Senders that do not wait send 297,000 messages a second to 24 shards, and 65,000 to one. These are single runs of 2 or 3 seconds; from one to another they differ by 10 % or more.

**New blocks.** On ext4 the first write of a block makes the file system commit its journal at the next flush. The probe's flushes over new blocks took 2.5 times as long as those over blocks written before. The file is not filled with zeros for that: it was declined for the wear (O5 B2 in [oltp-store-design.md](oltp-store-design.md)). The price goes as a store begins to use its blocks again.

**Not built:** a barrier that a fiber waits for, for shards inside of a reactor; a partition instead of the file; parts on several disks.
