# 2 · pagedmind: an operating system inside a language model

*Read `sched.c` after OSTEP chapter 9, and `mem.c` after chapter 22.*

One cook, many guests. Each guest has a notebook with everything that was said at the table so far, and the cook must read
the **whole** notebook before saying the next word. The desk has room for only a few pages. The rest is on a shelf in the cellar.

Two questions come up all evening: which guest is next, and which pages go to the cellar?

| In the story | In a language model server | In the operating system |
|---|---|---|
| the cook | the GPU | the CPU |
| a guest | a request ("write me a story") | a process |
| the notebook | the **KV cache**: what the model remembers of the text so far | its address space |
| 16 lines of it | a block of 16 tokens | a page |
| the desk | GPU memory | physical memory (frames) |
| the cellar | ordinary RAM or an SSD | swap |

This is how real servers work. The program vLLM became famous for exactly this idea, and its paper says that it took it
from the paging of operating systems.

**What is real and what is not.** The model is real. It has 185,000 numbers, was trained for this project, and computes every letter you see.
The *time* is simulated, with rough numbers for a 7-billion model on one graphics card, so that the results are the same on every computer.

## 1. See it work first

```powershell
.\run 2 demo
```

The first picture shows who has the GPU. The second one is the memory: every column is a frame and the letter is its owner.
`*` is a page that A and B share, because both texts begin with the same words.

```powershell
.\run 2 ask "why did nobody wake up"
```

It knows 18 questions. Ask anything else, and you see what a small model does when it does not know.

## 2. Guess first

Write the answers down, then run the command.

1. Four people want long stories, twelve ask short questions. Which scheduler lets the questions wait longest? → `.\run 2 sched`
2. Shorter time slices give faster first answers. So why not one token per slice? → `.\run 2 slice`
3. Six stories take turns, and memory is short. Is LRU better or worse than throwing out a **random** page? → `.\run 2 evict`
4. Ten chats begin with the same 161 characters. Roughly how much memory does sharing save? → `.\run 2 share`

<details><summary>Answers, as measured</summary>

**1.** First come, first served. The questions wait 14.4 seconds for their first letter, behind the long stories. This is the **convoy effect** (ch 7.3).

| | Questions: first letter | Questions: complete | Stories: complete |
|---|---|---|---|
| FCFS | 14.38 s | 14.93 s | 12.45 s |
| STCF (cheats, it knows the lengths) | 0.05 s | 0.60 s | 16.72 s |
| Round robin | 0.87 s | 3.91 s | 25.44 s |
| MLFQ | 0.10 s | 3.15 s | 25.25 s |
| FAIR | 0.31 s | 3.49 s | 25.52 s |

MLFQ starts the questions almost as fast as STCF, without knowing anything in advance. But nothing is free: the stories take twice as long.

**2.** Because every switch moves pages. With one token per slice and an SSD as swap, **36.6 %** of the time is spent moving pages.
With 8 tokens it is 7.8 %, with 128 tokens 0.6 %, but then the first letter takes 9.8 seconds. If the swap is in fast RAM, short slices are cheap (6.4 %).

**3.** Worse! With 50 frames: LRU 1,363 page faults, random 605. The requests take turns in a circle, so the page that was not
used for the longest time is exactly the one needed next. The book shows this as the "looping" workload (ch 22.6).
"Farthest" has 406, because it asks the scheduler who comes next. A normal OS cannot look into the future. Here, the queue **is** the future.

**4.** 39 frames instead of 130.

</details>

## 3. The code, in six steps

About 1,000 lines with the tests. The scheduler is the easy half.

| Step | Open | What to understand |
|---|---|---|
| 1 | `sched.h` | What we keep per request. Compare it with the process control block in ch 4.5 |
| 2 | `sched.c`, `before()` | **All five schedulers are one line each.** Cover the lines and write them yourself |
| 3 | `sched.c`, `sched_run()` | The main loop: who arrived, who is next, run one token, move the clock |
| 4 | `mem.h`, then `mem.c` parts 1 and 3 | Page table, present or not, page fault, dirty bit |
| 5 | `mem.c` part 2 | Who has to leave? Five policies |
| 6 | `mem.c` part 4 | Sharing pages, and fork with copy-on-write |

You may treat `model.c` (100 lines) and `train.py` as a black box: text goes in, a score for every possible next letter comes out.

## 4. The ideas, with the place to see them

| Idea | In one sentence | Where |
|---|---|---|
| Response and turnaround time (ch 7) | When does it begin, when is it done? Good for one is often bad for the other | `sched.h`, top; `2 sched` |
| MLFQ (ch 8) | Nobody knows how long a job is, so watch it: who uses up the slice moves down | `slice_over()` |
| Priority boost (ch 8.3) | Every 10 seconds everybody goes back up, so that nobody starves | `sched_run()`, `next_boost` |
| Tickets, vruntime (ch 9) | Who has had the least, compared with their share, is next | `before()`, case `FAIR` |
| Internal fragmentation (ch 16, 18) | Reserving the maximum wastes 71 %, pages of 16 waste 5 % | `2 share`, number 2 |
| Page fault (ch 21) | The page exists, but not here. Make room, fetch it, go on as if nothing had happened | `page_fault()` |
| Dirty bit (ch 22.9) | A page that did not change does not have to be written again | `get_frame()` |
| Clock (ch 22.8) | Almost LRU, for the price of one bit | `choose_victim()` |
| Copy-on-write (ch 23.5) | Share until somebody writes | `mem_prepare()` |

## 5. Where people get tripped up

**Wrong idea:** "LRU is the good policy and random is the stupid one."

**Right idea:** LRU is a *bet*: what was used recently will be used again soon. Under round robin, that bet is always wrong. First ask
what the program does, then choose the policy.

## 6. Break it yourself

Change one thing, then run `.\run test 2`.

| Break | Where | What happens |
|---|---|---|
| 1. In `pick()`, replace `slice_used > 0` with `slice_used < config.slice` | `sched.c` | Every text is still correct, but one user gets 100 % of the GPU. **This was a real bug while this was written.** The text test did not see it, only the picture did, so `fair_shares()` was added |
| 2. Delete the line that sets `dirty = 1` | `mem.c` | Pages are thrown away without being saved. The model "remembers" old things and writes another text |
| 3. Replace `pages[old].users > 1` with `0` | `mem.c`, `mem_prepare()` | Forked requests write into each other's memory. Only the forks, M and N, notice |

## 7. Build something

1. Easy: add a scheduler "shortest question first" (by `nprompt`). It takes a new name (in `sched.h` and `sched_names`) and one line in `before()`. Where does it stand in `2 sched`?
2. Medium: MLFQ can be cheated: stop just before the slice ends. Our version does not fall for it. Find the reason in `sched.c`, then remove it and build a cheater.
3. Hard: when memory is short, real servers sometimes throw the pages away and compute them again instead of swapping. Add that, and find out when it is faster.

## 8. Questions an interviewer will ask

| Question | Where the answer is |
|---|---|
| Why does a language model need so much memory while it writes? | Top of this page: the whole notebook, for every word |
| How does vLLM serve more users with the same card? | `2 share`, numbers 1 and 2 |
| FCFS or round robin for a chat service? | `2 sched`. Say which number you care about first |
| How do you test a memory manager? | Top of `test.c`: "nobody notices" |
| Is LRU always good? | Section 5 |

## Honest limits

- The clock is simulated. Only compare the results with each other. They say nothing about a particular graphics card.
- One request at a time. Real servers compute one token for many requests together (batching), which matters a lot for them.
- The page table is a plain array of 24 entries. There is no TLB and no multi-level table. Chapters 19 and 20 are not in here.
