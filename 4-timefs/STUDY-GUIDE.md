# 4 · timefs: a file system that never forgets

*Read after OSTEP chapter 40. Part 4 of `fs.c` after chapters 42 and 43.*

Think of a shopkeeper who writes in pen. They never erase. If a price changes, they write the new price on the next empty line,
and at the end of the day they write on the cover: "valid from page 57".

Two good things follow, and nobody planned them separately:

- If they faint in the middle of writing, the cover still says the old page number, and the old book is **complete**.
- If you want to know last Tuesday's price, just start from last Tuesday's page number.

timefs is that book. It never overwrites a block that is in use. So it survives a power cut, and it can show you the past.

| In the story | In the file system |
|---|---|
| an empty line | a free block |
| the page number on the cover | the **superblock** |
| changing the cover | a **commit** |
| an old page number | a **snapshot** |
| buying a new book, copying only what still counts | the **cleaner** (garbage collection) |

## 1. See it work first

```powershell
.\run 4 demo
```

It deletes photos and gets them back from three seconds ago. Now try it yourself. This opens a shell on your own disk:

```powershell
.\run 4 make /tmp/my.img 64
```
```powershell
.\run 4 shell /tmp/my.img
```

Inside, create files, delete them, and look around with `ls .time` and `cat .time/30s/file`. Leave with `exit`. Then:

```powershell
.\run 4 history /tmp/my.img
```
```powershell
.\run 4 diff /tmp/my.img
```

## 2. Guess first

1. You change **one byte** in a small file. How many blocks must be written? (Nothing may be overwritten, and a block must point to the new one ...)
2. The disk is told: write block A, then write block B. The power fails. Can B be on the disk, and A not?
3. What is the past of a file that you *delete*? Does `rm` make any space free?

<details><summary>Answers</summary>

1. **Four.** (1) The data. (2) The block with the file's inode, because the inode now points to the new data. (3) The root block, because
   it points to the inode block. (4) The superblock, because it points to the root. In a big file or a big file system there are
   pointer blocks in between, so it is more. This is the price of never overwriting. It gets cheaper when many changes share one commit.
2. **Yes.** Disks have a cache and choose their own order. That is why there is `disk_flush()`, and why step 2 of `fs_commit()` exists.
   Delete it, and 187 of 7,155 simulated power cuts lose data.
3. `rm` makes nothing free, because the old versions still need the blocks. Space comes back when the disk is full and the older half
   of the history is dropped. Look at `make_room()`.

</details>

## 3. The code, in seven steps

| Step | Open | What to understand |
|---|---|---|
| 1 | `fs.h` | The whole format of the disk on one page. Draw the arrows: superblock → root → inode table → inode → data |
| 2 | `fs.c` parts 2 and 3 | Finding block number `n` of a file through direct, single and double pointers (ch 40.3) |
| 3 | `fs.c` part 4 | **The heart: `fs_commit()`.** After every line ask: what if the power fails here? |
| 4 | `crash_test.c` | Exactly that question, 7,312 times |
| 5 | `fs.c` part 5 | The cleaner. It is the mark-and-sweep of the Java garbage collector |
| 6 | `fs.c` parts 7 and 8 | Files and directories. A directory is a file with a table of (name, inode number) |
| 7 | `fuse.c` | How Linux asks a normal program "what is in this directory?" |

## 4. The ideas, with the place to see them

| Idea | In one sentence | Where |
|---|---|---|
| Inode (ch 40) | Everything about a file, except its name | `fs.h` |
| Multi-level index (ch 40.3) | Small files are fast, large files are possible | `find_block()` |
| Hard link (ch 39) | Two names for one inode. The file is gone when the count is 0 | `fs_link()`, `remove_link()` |
| Deleted but open (ch 39) | A program may go on reading a file without a name | `fs_drop_if_unused()` |
| Crash consistency (ch 42) | All of a change or nothing of it, never half | `fs_commit()` |
| Log-structured (ch 43) | Write one after the other into free space, never back and forth | `alloc_block()` |
| Cleaner (ch 43.9) | What no version can reach is garbage | `sweep()` |
| Checksum in the parent (ch 44) | A disk can return wrong data without an error. The pointer knows what must be there | `ptr` in `fs.h`, `read_block()` |

You know this design already: **git** works the same way. Commits point to trees, trees point to files, and nothing is ever changed.

## 5. Where people get tripped up

**Wrong idea:** "I called `write()`, so it is on the disk."

```
write()                 ->  in the memory of the kernel or the file system
fs_commit(), step 1     ->  in the cache of the disk
disk_flush()            ->  now it is on the disk
```

**Right idea:** only `fsync()` gives you a promise. Without it, timefs may lose the last second, and ext4 usually the last five. That is
why a database calls `fsync` at every commit.

## 6. Break it yourself

Change one thing, then run `.\run 4 crash`.

| Break | Where | What happens |
|---|---|---|
| 1. Delete the `disk_flush()` before the superblock | `fs_commit()` | 187 of 7,155 crashes lose data. The cover points to pages that were never written |
| 2. Write the superblock always to block 0 instead of `seq % 2` | `write_super()` | 76 of 7,312 crashes: the disk does not start. Why is *one* superblock not enough? |

`4 crash` also breaks the file system in three ways by itself, to prove that the test would notice.

## 7. Build something

1. Easy: let `.time/yesterday` work.
2. Medium: `timefs restore disk.img <version> <path>`, which brings one file back.
3. Hard: keep two copies of every block, and when a checksum is wrong, repair it from the other one. Then `bit rot` changes from "noticed" to "repaired".

## 8. Questions an interviewer will ask

| Question | Where the answer is |
|---|---|
| What happens when the power fails during a write? | The comment above `fs_commit()`. Compare with journaling (ch 42.3) |
| Journal or copy-on-write? | A journal writes data twice. Copy-on-write writes once, but also everything above it, and needs a cleaner |
| How are snapshots free? | Section "story" above: an old page number |
| How do you test something that only happens in a power cut? | The top of `crash_test.c` |
| Why is the checksum not stored next to the data? | Comment above `ptr` in `fs.h` |

## Measured

| | timefs | ext4 on the same computer |
|---|---|---|
| Write 64 MB and fsync | 290 to 330 MB/s | 1,300 to 2,100 MB/s |
| Read it | 430 MB/s | 5,200 MB/s |
| Create 2,000 small files | 1.0 s | 0.04 s |

It is slower because every operation travels from the program to the kernel, to timefs, and back. ext4 is part of the kernel.

## Honest limits

- **Do not keep your only copy of anything in here.** It was tested hard, but for one day.
- It is visible only in the shell it opens, because nothing here needs administrator rights.
- Damage is *noticed*, not repaired: there is no second copy.
- Files up to about 1 GB, names up to 122 bytes, at most 160 versions. When there are more, it thins out the older ones.
- Starting takes longer the more files there are, because the list of free blocks is computed and not stored.
- The power cuts are simulated. A real disk that lies about "flush" could still lose data.
