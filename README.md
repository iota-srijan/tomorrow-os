# tomorrow-os

Every few years somebody builds something "completely new", and inside it is an idea from your operating systems book.
AI agents need a **sandbox**. Language model servers need **paging** and a **scheduler**. Undo for a whole disk is a **log-structured file system**.

So here are four small, working programs for problems of today and tomorrow. Each one covers one part of
*Operating Systems: Three Easy Pieces* (OSTEP), and they are numbered in the order of the book.

| | Project | What it does | Book part | Chapters |
|---|---|---|---|---|
| 1 | [cage](1-cage/STUDY-GUIDE.md) | Runs code written by an AI in a locked room. It shows what the code changed and asks: keep it? | Virtualization (CPU) | 4 to 6, 13 |
| 2 | [pagedmind](2-pagedmind/STUDY-GUIDE.md) | Runs a real (tiny) language model, with paging and a scheduler for its memory and its time | Virtualization (CPU and memory) | 7 to 9, 13 to 18, 21 to 23 |
| 3 | [multiverse](3-multiverse/STUDY-GUIDE.md) | Runs a threaded program in every possible order and shows you the one that breaks | Concurrency | 26 to 32 |
| 4 | [timefs](4-timefs/STUDY-GUIDE.md) | A file system that you can really mount. Every second of the past stays readable | Persistence | 36 to 44 |

About 4,800 lines of C, no libraries. Nothing is a mock-up: the sandbox, the threads, the model and the file system really run.

## Start

You need Linux on x86-64 (on Windows: WSL2 with Ubuntu), `gcc` and `python3`. No root, but the kernel must allow unprivileged
user namespaces. Compiled programs go to `~/.tomorrow-os`, so this folder stays clean.

In PowerShell, in this folder. `run.cmd` starts the Linux programs in your WSL Ubuntu.

```powershell
.\run 1 demo
```
```powershell
.\run 2 demo
```
```powershell
.\run 3 lost-wakeup
```
```powershell
.\run 4 demo
```

Inside Ubuntu it is the same with `./run.sh 1 demo`. All tests together take about three minutes:

```powershell
.\run test
```

The book is free to read at [ostep.org](https://ostep.org). Chapter and figure numbers can differ a little between editions.

## How to study with this

Do not read the code now. Read it **after** the chapter, because then you know the names of everything in it.

1. Read the chapter.
2. Open the study guide of the project and answer the **"Guess first"** question on paper.
3. Run the program. Were you right? If not, that is the most useful minute of the day.
4. Read the one or two files in the table below.
5. **Break it** as the guide says, and look at which test complains. Then repair it.

## The path, chapter by chapter

| OSTEP | Topic | Look at | Try |
|---|---|---|---|
| 4 | Processes | 1 `cage.c`. The process control block of a *request*: 2 `sched.h` | `1 demo` |
| 5 | fork, exec, wait | 1 `room.c`, the last 40 lines. 4 `main.c`, `mount_and_run()` | guide 1, exercise 1 |
| 6 | Limited direct execution, system calls, context switch | 1 `gate.c`. 3 `engine.c` part 1: a context switch in ten lines | `1 cost` |
| 7 | Scheduling: FCFS, STCF, round robin | 2 `sched.c`, `before()` | `2 sched`, `2 slice` |
| 8 | MLFQ | 2 `sched.c`, `slice_over()` and the boost | `2 demo` |
| 9 | Proportional share | 2 `sched.c`, `vruntime` | `2 tickets` |
| 13, 15 | Address spaces, translation | 2 `mem.h`, then `mem_prepare()` | `2 demo` |
| 16, 17 | Segments, free space, fragmentation | 2 `main.c`, `share()` number 2 | `2 share` |
| 18 | Paging | 2 `mem.c` part 1 | `2 share` |
| 21 | Swapping: present bit, page fault | 2 `mem.c` part 3 | `2 demo` |
| 22 | Which page has to leave? | 2 `mem.c` part 2 | `2 evict` |
| 23 | Copy-on-write | 2 `mem.c`, `mem_prepare()`. Again with files: 1 `room.c`, the overlay | `2 share` |
| 26, 27 | Threads, races | 3 `cases.c`, then `engine.c` parts 2 and 3 | `3 counter` |
| 28 | Locks | 3 `cases.c`, "building a lock" | `3 flag-lock`, `3 peterson` |
| 29 | Lists with locks | 3 `cases.c` | `3 list` |
| 30 | Condition variables | 3 `cases.c` | `3 lost-wakeup`, `3 buffer-if` |
| 31 | Semaphores, philosophers | 3 `cases.c` | `3 dinner` |
| 32 | Deadlock and other bugs | 3 `cases.c` | `3 atomicity`, `3 connection-pool` |
| 36, 37 | Devices, disks | 4 `disk.c` (62 lines) | |
| 39 | Files and directories | 4 `fs.c` parts 7 and 8 | `4 shell` |
| 40 | Inodes, multi-level index | 4 `fs.h`, then `fs.c` part 3 | |
| 42 | Crash consistency | 4 `fs.c` part 4, then `crash_test.c` | `4 crash` |
| 43 | Log-structured file systems | 4 `fs.c` parts 4 and 5 | `4 demo` |
| 44 | Checksums | 4 `fs.c` parts 1 and 2 | `4 crash`, the line "bit rot" |

**Not covered:** 10 (several CPUs), 19 (the TLB), 20 (smaller page tables), 33 (events), 38 (RAID), 41 (FFS) and 47 to 50 (distributed systems).
For those, use the book's own simulators.

### With my college slides

| Slides | Goes with |
|---|---|
| Module 1 and 2 (processes, system calls) | project 1 |
| 3.1 CPU scheduling | project 2, `2 sched` |
| 3.2, 3.3 (threads, synchronization) and Deadlock | project 3 |
| MM_1 to MM_3 (memory management) | project 2, `2 evict`, `2 share` |
| File system, disk scheduling | project 4 (the order of disk arm movements is not in it) |

## What was tested

| | Result |
|---|---|
| cage | 37 of 37: escapes, theft, endless loops, fork bombs, and that normal work (gcc) still works |
| pagedmind | 200 combinations of scheduler, eviction rule and memory size: every text identical to the one written alone |
| multiverse | 23 of 23 cases judged correctly. 811 random programs: same endings as trying every order by brute force |
| timefs | 7,312 simulated power cuts, 0 lost data (45,619 in a longer run). 3,000 random operations identical to Linux. gcc, SQLite and git work on it |

Every project was also broken on purpose, to see whether its tests notice. Three times they did not, and the tests were improved.
The same breaks are now your exercises.

Only tested on one computer: WSL2 Ubuntu, Linux 6.6, x86-64. Each guide ends with the honest limits of its project.
